#!/bin/sh
# Starts tests/resets, then has a script flash a copy of tests/uart cut short, as a build still
# writing it would leave it, and then the whole file. Fails unless the cut copy is refused and the
# whole one replaces the running firmware.
#   ci/flash-again-test.sh PICOCALC_SIM RESETS_UF2 UART_UF2
set -u
picocalc_sim=$1
first=$2
second=$3
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
head -c 8192 "$second" >"$work/cut.uf2"
cat >"$work/flash.pcs" <<EOF
wait 1000
flash $work/cut.uf2
wait 500
flash $second
wait 1500
quit 0
EOF
timeout 120 "$picocalc_sim" --headless --console --flash none --no-card --board pico2 \
    --script "$work/flash.pcs" "$first" >"$work/out.log" 2>"$work/err.log"
rc=$?
tr -d '\r' <"$work/out.log" >"$work/out.txt"
why=
[ $rc -eq 0 ] || why="exit $rc"
grep -q '^RESET PASS' "$work/out.txt" || why="${why:+$why, }the first firmware did not run"
grep -q 'cut.uf2 lacks [0-9]* of its blocks' "$work/err.log" || why="${why:+$why, }the cut copy was not refused"
grep -q '^UART0 READY' "$work/out.txt" || why="${why:+$why, }the whole file did not replace it"
if [ -n "$why" ]; then
    echo "FAIL $(basename "$second"): $why"
    sed 's/^/    /' "$work/out.txt" "$work/err.log" | tail -n 30
    exit 1
fi
echo "ok   $(basename "$second") (a cut copy refused: $(sed -n 's/.*cut.uf2 lacks \([0-9]*\) of.*/\1/p' "$work/err.log") blocks missing; the whole file flashed and ran)"
