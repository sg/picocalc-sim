#!/bin/sh
# Runs tests/resets, which resets a UART and an SPI block while each has an event queued, and fails
# unless it prints RESET PASS over UART0.
#   ci/reset-test.sh PICOCALC_SIM UF2
set -u
picocalc_sim=$1
uf2=$2
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

PICOCALC_SIM_STOP_AT_MS=1000 timeout 120 "$picocalc_sim" --headless --unthrottled --console \
    --flash none --no-card --board pico2 "$uf2" >"$work/out.log" 2>"$work/err.log"
rc=$?
tr -d '\r' <"$work/out.log" >"$work/out.txt"
summary=$(grep '^RESET ' "$work/out.txt")
if [ $rc -ne 0 ] || ! grep -q '^RESET PASS' "$work/out.txt" || grep -q '^RESET FAIL' "$work/out.txt"; then
    echo "FAIL $(basename "$uf2"): ${summary:-no result (exit $rc)}"
    sed 's/^/    /' "$work/out.txt" "$work/err.log"
    exit 1
fi
echo "ok   $(basename "$uf2") (${summary#RESET PASS: })"
