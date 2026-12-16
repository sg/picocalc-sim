#!/bin/sh
# Runs tests/uart, which a script sends input to on UART0 and UART1, and fails unless it prints
# UART PASS over UART0.
#   ci/uart-test.sh PICOCALC_SIM UF2
set -u
picocalc_sim=$1
uf2=$2
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

# Throttled, so the firmware is waiting for the input when the script's host-timed waits send it.
timeout 120 "$picocalc_sim" --headless --console --flash none --no-card --board pico2 \
    --script "$(dirname "$uf2")/uart.pcs" "$uf2" >"$work/out.log" 2>"$work/err.log"
rc=$?
tr -d '\r' <"$work/out.log" >"$work/out.txt"
summary=$(grep '^UART \(PASS\|FAIL\)' "$work/out.txt")
if [ $rc -ne 0 ] || ! grep -q '^UART PASS' "$work/out.txt" || grep -q '^UART FAIL' "$work/out.txt"; then
    echo "FAIL $(basename "$uf2"): ${summary:-no result (exit $rc)}"
    sed 's/^/    /' "$work/out.txt" "$work/err.log"
    exit 1
fi
echo "ok   $(basename "$uf2") (${summary#UART PASS: })"
