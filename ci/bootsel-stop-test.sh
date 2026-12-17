#!/bin/sh
# Starts the Pico 2 with erased flash, so the boot ROM finds nothing to boot, and fails unless
# PICOCALC_SIM_STOP_AT_MS ends the run at exactly that emulated time, on Raspberry Pi's ROM and on
# the stand-in, whose BOOTSEL stops both cores, both unthrottled and at device speed.
#   ci/bootsel-stop-test.sh PICOCALC_SIM
set -u
picocalc_sim=$1
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
fail=

for rom in A4 stand-in; do
    for speed in --unthrottled ""; do
        name="$rom${speed:+ unthrottled}"
        PICOCALC_SIM_STOP_AT_MS=500 timeout 30 "$picocalc_sim" --headless $speed --trace --rp2350-rom $rom \
            --flash none --erase-flash --no-card --board pico2 >/dev/null 2>"$work/err.log"
        rc=$?
        tr -d '\r' <"$work/err.log" >"$work/err.txt"
        if [ $rc -eq 124 ]; then
            echo "FAIL $name: still running 30 s after starting"
        elif [ $rc -ne 0 ] || ! grep -q 'stopped at 0\.500 s emulated' "$work/err.txt"; then
            echo "FAIL $name: it did not stop at 0.500 s emulated (exit $rc)"
        else
            echo "ok   $name (stopped at 0.500 s emulated)"
            continue
        fi
        sed 's/^/    /' "$work/err.txt" | tail -n 10
        fail=1
    done
done
[ -z "$fail" ]
