#!/bin/sh
# Writes tests/elf's app, as its UF2 and as its ELF file, over a stand-in for uf2loader's first stage
# whose partition table is in the second block of its block loop, and fails unless the app lands in
# the app partition, the loader is left as it was, and the app boots from the partition on Raspberry
# Pi's boot ROM and on picocalc-sim's stand-in.
#   ci/partition-test.sh PICOCALC_SIM TESTS_ELF_DIR
set -u
picocalc_sim=$1
dir=$2
here=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
fail=

python3 -I "$here/partition-loader.py" make "$work/loader.uf2" || exit 1
for app in elf-pico2.uf2 elf-pico2.elf; do
    for rom in A4 stand-in; do
        rm -f "$work/flash.bin"
        # Raspberry Pi's ROM writes the loader because the stand-in, with nothing bootable in flash,
        # waits in BOOTSEL beyond PICOCALC_SIM_STOP_AT_MS.
        PICOCALC_SIM_STOP_AT_MS=50 timeout 60 "$picocalc_sim" --headless --flash "$work/flash.bin" --erase-flash \
            --no-card --board pico2 "$work/loader.uf2" >/dev/null 2>"$work/err.log"
        PICOCALC_SIM_STOP_AT_MS=300 timeout 60 "$picocalc_sim" --headless --rp2350-rom $rom --console \
            --flash "$work/flash.bin" --no-card --board pico2 "$dir/$app" >"$work/out.log" 2>"$work/err.log"
        rc=$?
        tr -d '\r' <"$work/out.log" >"$work/out.txt"
        if ! where=$(python3 -I "$here/partition-loader.py" check "$work/flash.bin" "$work/loader.uf2" \
            "$dir/elf-pico2.uf2"); then
            echo "FAIL $app on $rom: $where"
        elif [ $rc -ne 0 ] || ! grep -q '^ELF STARTED in flash$' "$work/out.txt"; then
            echo "FAIL $app on $rom: it did not boot from the app partition (exit $rc)"
        else
            echo "ok   $app on $rom (in the app partition at 0x2000, loader kept)"
            continue
        fi
        sed 's/^/    /' "$work/out.txt" "$work/err.log" | tail -n 20
        fail=1
    done
done
[ -z "$fail" ]
