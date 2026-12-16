#!/bin/sh
# Runs tests/elf from its ELF files, one for flash and one for RAM, and fails unless each starts,
# the lockup it ends in is reported inside stop_here, and the flash one runs exactly as its UF2 does.
#   ci/elf-test.sh PICOCALC_SIM TESTS_ELF_DIR
set -u
picocalc_sim=$1
dir=$2
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
fail=

run() {
    PICOCALC_SIM_STOP_AT_MS=300 timeout 60 "$picocalc_sim" --headless --unthrottled --console --trace --flash none \
        --no-card --board pico2 "$1" >"$work/out.log" 2>"$work/err.log"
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

[ -z "$fail" ]
