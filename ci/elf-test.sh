#!/bin/sh
# Runs tests/elf from its ELF files, one for flash and one for RAM, and fails unless each starts,
# the lockup it ends in is reported inside stop_here, and the flash one runs exactly as its UF2 does.
# The UF2 must then take its names from the ELF file beside it, but not from another build's ELF file
# there, and a UF2 alone must take them from --symbols or a script's debug symbols, which a restart
# keeps; and a breakpoint on a function must move to where new names put it.
#   ci/elf-test.sh PICOCALC_SIM TESTS_ELF_DIR
set -u
picocalc_sim=$1
dir=$2
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
fail=

run() {
    PICOCALC_SIM_STOP_AT_MS=300 timeout 60 "$picocalc_sim" --headless --unthrottled --console --trace --flash none \
        --no-card --board pico2 "$@" >"$work/out.log" 2>"$work/err.log"
    tr -d '\r' <"$work/out.log" >"$work/out.txt"
}

# check NAME FILE WHERE
check() {
    run "$2"
    if ! grep -q "^ELF STARTED in $3\$" "$work/out.txt"; then
        echo "FAIL $1: it did not start in $3"
    elif ! grep -q "function names from" "$work/err.log"; then
        echo "FAIL $1: no function names were read"
    elif ! grep -q "locked up: undefined instruction at pc=[0-9a-f]* (stop_here" "$work/err.log"; then
        echo "FAIL $1: the lockup was not reported inside stop_here"
    else
        echo "ok   $1 ($(grep -o 'locked up: .*' "$work/err.log" | head -n 1))"
        return
    fi
    sed 's/^/    /' "$work/err.log" | tail -n 10
    fail=1
}

check "ELF in flash" "$dir/elf-pico2.elf" flash
check "ELF in RAM" "$dir/elf-ram-pico2.elf" RAM

run "$dir/elf-pico2.elf"
from_elf=$(grep -o 'state digest [0-9a-f]*' "$work/err.log")
run "$dir/elf-pico2.uf2"
from_uf2=$(grep -o 'state digest [0-9a-f]*' "$work/err.log")
if [ -n "$from_elf" ] && [ "$from_elf" = "$from_uf2" ]; then
    echo "ok   ELF and UF2 run the same ($from_elf)"
else
    echo "FAIL ELF and UF2 differ: '$from_elf' and '$from_uf2'"
    fail=1
fi

in_stop_here() {
    grep -c "locked up: undefined instruction at pc=[0-9a-f]* (stop_here" "$work/err.log"
}

# names NAME LOCKUPS_NAMED [LOG_LINE] ARGS...: runs with ARGS, and fails unless that many lockups were
# reported inside stop_here and LOG_LINE, if not empty, was logged.
names() {
    what=$1 want=$2 line=$3
    shift 3
    run "$@"
    got=$(in_stop_here)
    if [ "$got" != "$want" ]; then
        echo "FAIL $what: $got lockups were named, not $want"
    elif [ -n "$line" ] && ! grep -q "$line" "$work/err.log"; then
        echo "FAIL $what: the log lacks '$line'"
    else
        echo "ok   $what"
        return
    fi
    sed 's/^/    /' "$work/err.log" | tail -n 10
    fail=1
}

cp "$dir/elf-pico2.uf2" "$work/alone.uf2"
cp "$dir/elf-pico2.uf2" "$work/other.uf2"
cp "$dir/elf-ram-pico2.elf" "$work/other.elf"
names "names from the ELF file beside a UF2" 1 "function names from .*elf-pico2\.elf" "$dir/elf-pico2.uf2"
names "no names for a UF2 alone" 0 "" "$work/alone.uf2"
names "no names from another build's ELF file beside a UF2" 0 "other.elf is from another build than other.uf2" \
    "$work/other.uf2"
names "names from --symbols" 1 "function names from .*elf-pico2\.elf" --symbols "$dir/elf-pico2.elf" "$work/alone.uf2"

cat >"$work/symbols.pcs" <<EOF
debug symbols "$dir/elf-pico2.elf"
wait 1000
restart
wait 1000
debug symbols
quit
EOF
timeout 60 "$picocalc_sim" --headless --unthrottled --trace --flash none --no-card --board pico2 \
    --script "$work/symbols.pcs" "$work/alone.uf2" >"$work/out.log" 2>"$work/err.log"
if [ "$(in_stop_here)" = 2 ] && grep -q "functions and [0-9]* variables from .*elf-pico2\.elf" "$work/err.log"; then
    echo "ok   names from debug symbols, kept through a restart"
else
    echo "FAIL names from debug symbols: $(in_stop_here) lockups were named, not 2, or debug symbols did not say"
    sed 's/^/    /' "$work/err.log" | tail -n 10
    fail=1
fi

# The RAM build's stop_here is elsewhere, so the breakpoint must move when the flash build's names
# replace its own. The machine stays halted through a restart, so halting it first makes the next
# run start from reset at debug run, whether or not the first one reached stop_here in the meantime.
cat >"$work/move.pcs" <<EOF
debug symbols "$dir/elf-ram-pico2.elf"
debug break stop_here
debug stops
debug symbols "$dir/elf-pico2.elf"
debug stops
debug halt
restart
debug run
debug wait 5000
debug dump $work/move.txt
quit
EOF
timeout 60 "$picocalc_sim" --headless --unthrottled --flash none --no-card --board pico2 \
    --script "$work/move.pcs" "$work/alone.uf2" >"$work/out.log" 2>"$work/err.log"
tr -d '\r' <"$work/move.txt" >"$work/move.lf" 2>/dev/null
ram=$(sed -n 's/.*: break stop_here (\(2[0-9a-f]*\)).*/\1/p' "$work/err.log")
flash=$(sed -n 's/.*: break stop_here (\(1[0-9a-f]*\)).*/\1/p' "$work/err.log")
if [ -n "$ram" ] && [ -n "$flash" ] &&
    grep -q "halted by the debugger at $flash (stop_here)" "$work/move.lf"; then
    echo "ok   a breakpoint on stop_here moved from $ram to $flash with the names and halted there"
else
    echo "FAIL a breakpoint on stop_here did not move with the names ('$ram' to '$flash') or halt there"
    sed 's/^/    /' "$work/err.log" | tail -n 10
    sed -n 1,4p "$work/move.lf" 2>/dev/null | sed 's/^/    /'
    fail=1
fi

[ -z "$fail" ]
