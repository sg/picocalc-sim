#!/bin/sh
# Runs tests/uart with TCP servers on UART0 and UART1, which ci/uart-tcp-client.py connects to as
# terminal programs, and fails unless the firmware's input checks pass over them.
#   ci/uart-tcp-test.sh PICOCALC_SIM UF2
set -u
picocalc_sim=$1
uf2=$2
here=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
port0=$((20000 + $$ % 20000))
port1=$((port0 + 1))
# Throttled, so the firmware is still waiting for input when the client sends it.
timeout 120 "$picocalc_sim" --headless --flash none --no-card --board pico2 --timeout 90 \
    --uart0-tcp "$port0" --uart1-tcp "$port1" "$uf2" >"$work/sim.log" 2>&1 &
sim=$!
trap 'kill $sim 2>/dev/null; rm -rf "$work"' EXIT
timeout 90 python3 "$here/uart-tcp-client.py" "$port0" "$port1" >"$work/client.log" 2>&1
rc=$?
summary=$(tr '\n' ';' <"$work/client.log" | sed 's/;$//; s/;/; /g')
if [ $rc -ne 0 ]; then
    echo "FAIL $(basename "$uf2"): ${summary:-no result} (exit $rc)"
    sed 's/^/    /' "$work/client.log" "$work/sim.log" | tail -n 40
    exit 1
fi
echo "ok   $(basename "$uf2") ($summary)"
