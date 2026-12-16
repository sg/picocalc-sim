#!/bin/sh
# Records tests/lcd with --gif for 1 s of emulated time, unthrottled and then at the PicoCalc's own
# pace, checks each file with ci/gif-check.py, and fails unless the two are the same byte for byte,
# as frames follow emulated time rather than the host's.
#   ci/gif-test.sh PICOCALC_SIM UF2
set -u
picocalc_sim=$1
uf2=$2
here=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
fail=

for pace in unthrottled throttled; do
    flag=
    [ "$pace" = unthrottled ] && flag=--unthrottled
    if PICOCALC_SIM_STOP_AT_MS=1000 timeout 120 "$picocalc_sim" --headless $flag --flash none --no-card --board pico2 \
        --gif "$work/$pace.gif" "$uf2" >"$work/$pace.log" 2>&1 &&
        result=$(python3 "$here/gif-check.py" "$work/$pace.gif" 1000 2>&1); then
        echo "ok   $pace: $result"
    else
        echo "FAIL $pace: ${result:-picocalc-sim failed}"
        sed 's/^/    /' "$work/$pace.log" | tail -n 10
        fail=1
    fi
done
if cmp -s "$work/unthrottled.gif" "$work/throttled.gif"; then
    echo "ok   the same file at either pace"
else
    echo "FAIL the file differs with the pace"
    fail=1
fi

[ -z "$fail" ]
