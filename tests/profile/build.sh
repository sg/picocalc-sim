#!/bin/sh
# Rebuilds profile-pico2.elf and profile-pico.elf with their UF2 files, which are kept prebuilt so CI
# needs no Pico SDK build. They are built with the least debug information that keeps the call
# frame information, to stay small. Needs PICO_SDK_PATH and the SDK's toolchain.
#   tests/profile/build.sh
set -eu
here=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
for board in pico2 pico; do
    cmake -S "$here" -B "$work/$board" -DPICO_BOARD=$board -DCMAKE_BUILD_TYPE=MinSizeRel >"$work/$board.log" 2>&1 ||
        { cat "$work/$board.log"; exit 1; }
    cmake --build "$work/$board" -j"$(nproc)" >>"$work/$board.log" 2>&1 || { cat "$work/$board.log"; exit 1; }
    cp "$work/$board/profile.elf" "$here/profile-$board.elf"
    cp "$work/$board/profile.uf2" "$here/profile-$board.uf2"
    echo "wrote $here/profile-$board.elf and profile-$board.uf2"
done
