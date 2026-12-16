#!/bin/sh
# Runs tests/gdb with the GDB server on, which ci/gdb-client.py debugs as GDB would, and fails
# unless each of its checks passes and the firmware printed what the debugger let it.
#   ci/gdb-test.sh PICOCALC_SIM BOARD ELF
# PICOCALC_SIM_ROM, if set, is the RP2040 boot ROM for the Pico build.
set -u
picocalc_sim=$1
board=$2
elf=$3
here=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
port=$((20000 + $$ % 20000))
timeout 120 "$picocalc_sim" --headless --console --flash none --no-card --board "$board" --timeout 90 \
    ${PICOCALC_SIM_ROM:+--rom "$PICOCALC_SIM_ROM"} --gdb "$port" "$elf" >"$work/out.log" 2>"$work/err.log" &
sim=$!
trap 'kill $sim 2>/dev/null; rm -rf "$work"' EXIT
timeout 90 python3 "$here/gdb-client.py" "$port" "$elf" >"$work/client.log" 2>&1
rc=$?
tr -d '\r' <"$work/out.log" >"$work/out.txt"
if [ $rc -ne 0 ] || ! grep -q '^GDB TEST RELEASED 589571165$' "$work/out.txt" ||
    ! grep -q '^GDB TEST DONE$' "$work/out.txt"; then
    echo "FAIL $(basename "$elf") on $board (exit $rc)"
    sed 's/^/    /' "$work/client.log" "$work/out.txt" "$work/err.log" | tail -n 40
    exit 1
fi
echo "ok   $(basename "$elf") on $board ($(grep -c '^ok' "$work/client.log") checks)"
