#!/bin/sh
# Rebuilds elf-pico2.elf, its UF2 and elf-ram-pico2.elf, which are kept prebuilt so CI needs no Pico
# SDK build. The ELF files keep their symbols but lose their debug information, to stay small.
# Needs PICO_SDK_PATH and the SDK's toolchain.
#   tests/elf/build.sh
set -eu
here=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cmake -S "$here" -B "$work/pico2" -DPICO_BOARD=pico2 -DCMAKE_BUILD_TYPE=MinSizeRel >"$work/pico2.log" 2>&1 ||
    { cat "$work/pico2.log"; exit 1; }
cmake --build "$work/pico2" -j"$(nproc)" >>"$work/pico2.log" 2>&1 || { cat "$work/pico2.log"; exit 1; }
arm-none-eabi-strip --strip-debug -o "$here/elf-pico2.elf" "$work/pico2/elf.elf"
arm-none-eabi-strip --strip-debug -o "$here/elf-ram-pico2.elf" "$work/pico2/elf_ram.elf"
cp "$work/pico2/elf.uf2" "$here/elf-pico2.uf2"
echo "wrote $here/elf-pico2.elf, elf-pico2.uf2 and elf-ram-pico2.elf"
