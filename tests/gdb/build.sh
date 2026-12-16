#!/bin/sh
# Rebuilds gdb-pico2.elf and gdb-pico.elf, which are kept prebuilt so CI needs no Pico SDK build.
# They keep their symbols but not their debug information, to stay small. Needs PICO_SDK_PATH and
# the SDK's toolchain.
#   tests/gdb/build.sh
set -eu
here=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
for board in pico2 pico; do
    cmake -S "$here" -B "$work/$board" -DPICO_BOARD=$board -DCMAKE_BUILD_TYPE=MinSizeRel >"$work/$board.log" 2>&1 ||
        { cat "$work/$board.log"; exit 1; }
    cmake --build "$work/$board" -j"$(nproc)" >>"$work/$board.log" 2>&1 || { cat "$work/$board.log"; exit 1; }
    cp "$work/$board/gdb.elf" "$here/gdb-$board.elf"
    echo "wrote $here/gdb-$board.elf"
done
