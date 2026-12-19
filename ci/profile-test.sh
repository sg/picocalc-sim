#!/bin/sh
# Runs tests/profile's build under the script's profile commands, and fails unless the machine ends
# up exactly as it does without the profiler, with samples taken at an odd interval and with
# callers too; ci/profile-check.py finds each function's known share of the time in the profile
# taken with callers, each instruction's and the time asleep where it belongs, recursion counted
# once and the interrupt handler's time kept from what it interrupted; a UF2 alone is profiled by
# address, and gets its names when the ELF file is loaded afterwards; and the commands refuse what
# they cannot do and report nothing once the samples are cleared; and sampling goes on after a
# restart.
#   ci/profile-test.sh PICOCALC_SIM pico2|pico ELF
# PICOCALC_SIM_ROM, if set, is the RP2040 boot ROM for the Pico build.
set -u
picocalc_sim=$1
board=$2
elf=$3
here=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
fail=

check() {
    if eval "$2"; then
        echo "ok   $board: $1"
    else
        echo "FAIL $board: $1"
        sed 's/^/    /' "$work/err.log" | tail -n 10
        fail=1
    fi
}

run() {
    timeout 120 "$picocalc_sim" --headless --flash none --no-card --board "$board" \
        ${PICOCALC_SIM_ROM:+--rom "$PICOCALC_SIM_ROM"} --script "$work/$1" "${2:-$elf}" >"$work/out.log" 2>"$work/err.log"
}
# A file without the CRs the Windows build writes.
text() {
    tr -d '\r' <"$work/$1"
}

# The whole machine as a dump shows it once core 0 reaches finished(), with the profiler off, on,
# and on with callers, sampling far more often than it does unasked.
for how in off "start every 7" "start calls every 7"; do
    name=$(echo "$how" | tr ' ' '-')
    {
        [ "$how" = off ] || echo "debug profile $how"
        echo "debug break finished"
        echo "debug wait 60000"
        echo "debug dump $work/dump-$name.txt"
        echo "debug profile 3"
        echo "quit 0"
    } >"$work/same.pcs"
    run same.pcs
    cp "$work/err.log" "$work/log-$name.txt"
done
check "the machine reached finished(): $(text dump-off.txt | sed -n 's/^== Core 0: //p')" \
    'text dump-off.txt | grep -q "^== Core 0: .*(finished)$"'
check "sampling every 7 us left the machine as it is without the profiler, over $(text log-start-every-7.txt | sed -n 's/.*Core 0: \([0-9.]* s\) sampled.*/\1/p')" \
    'grep -q "Core 0: [0-9.]* s sampled" "$work/log-start-every-7.txt" && cmp -s "$work/dump-off.txt" "$work/dump-start-every-7.txt"'
check "and so did sampling with callers" \
    'grep -q "with callers" "$work/log-start-calls-every-7.txt" && cmp -s "$work/dump-off.txt" "$work/dump-start-calls-every-7.txt"'

{
    echo "debug profile start calls"
    echo "debug break finished"
    echo "debug wait 60000"
    echo "debug profile stop"
    echo "debug profile write $work/report.txt"
    echo "debug profile folded $work/folded.txt"
    echo "debug profile 4"
    echo "quit 0"
} >"$work/shares.pcs"
run shares.pcs
check "the profile was written, and its first lines logged: $(grep -m1 'Profile:' "$work/err.log" | tr -d '\r' | sed 's/.*Profile: //')" \
    '[ -s "$work/report.txt" ] && [ -s "$work/folded.txt" ] && grep -q "Profile: a sample every 100 us of emulated time with callers, not sampling" "$work/err.log" && grep -q "spin_heavy" "$work/err.log"'
text report.txt >"$work/report.unix"
text folded.txt >"$work/folded.unix"
python3 "$here/profile-check.py" "$board" "$work/report.unix" "$work/folded.unix" || fail=1

# A restart takes emulated time back to zero, and the machine stays halted through it.
{
    echo "debug profile start"
    echo "debug break finished"
    echo "debug wait 60000"
    echo "debug profile 1"
    echo "restart"
    echo "debug run"
    echo "debug wait 60000"
    echo "debug profile 1"
    echo "quit 0"
} >"$work/again.pcs"
run again.pcs
sampled() {
    tr -d '\r' <"$work/err.log" | sed -n 's/.*Core 0: \([0-9]*\)\.\([0-9]*\) s sampled.*/\1\2/p' | sed -n "$1p" | sed 's/^0*//'
}
check "sampling goes on through a restart: $(sampled 1) ms sampled before it and $(sampled 2) ms once the firmware had run again" \
    '[ -n "$(sampled 1)" ] && [ -n "$(sampled 2)" ] && [ "$(sampled 2)" -ge $(($(sampled 1) * 19 / 10)) ]'

# The UF2 with no ELF file beside it, so that no names are loaded with it, run to finished() by
# the address the first dump has for it.
cp "$(dirname "$elf")/$(basename "$elf" .elf).uf2" "$work/alone.uf2"
finished=$(text dump-off.txt | sed -n 's/^== Core 0: .* at \([0-9a-f]\{8\}\) (finished)$/\1/p')
{
    echo "debug profile start"
    echo "debug break 0x$finished"
    echo "debug wait 60000"
    echo "debug profile write $work/alone.txt"
    echo "debug profile folded $work/none.txt"
    echo "debug symbols $elf"
    echo "debug profile write $work/named.txt"
    echo "debug profile start every 0"
    echo "debug profile sideways"
    echo "debug profile clear"
    echo "debug profile"
    echo "quit 0"
} >"$work/alone.pcs"
run alone.pcs "$work/alone.uf2"
# The function with the most of core 0's time in a report.
top() {
    text "$1" | sed -n '/^Core 0:/,/^Core 0: the/p' | sed -n '3s/.* //p'
}
check "a UF2 alone is profiled by address, the most time in $(top alone.txt)" \
    'top alone.txt | grep -q "^2000[0-9a-f]\{4\}-2000[0-9a-f]\{4\}$" && ! text alone.txt | grep -q "spin_"'
check "the same samples have their names once the ELF file is loaded, the most time in $(top named.txt)" \
    '[ "$(top named.txt)" = spin_heavy ] && text named.txt | grep -q "(spin_heavy+0x2)$"'
check "callers are refused for samples taken without them, as are a time of 0 and a command that is not one" \
    '[ ! -e "$work/none.txt" ] && grep -q "The samples have no callers" "$work/err.log" && grep -q "\"0\" is not a time between samples" "$work/err.log" && grep -q "There is no profile command \"sideways\"" "$work/err.log"'
check "once cleared there is nothing to report" \
    'grep -q "The samples were cleared" "$work/err.log" && grep -q "No samples have been taken" "$work/err.log"'

[ -z "$fail" ]
