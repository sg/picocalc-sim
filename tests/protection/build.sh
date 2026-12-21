#!/bin/sh
# Rebuilds protection.uf2, which is kept prebuilt so CI needs no Arm compiler.
#   tests/protection/build.sh
set -eu
here=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
flags="-mcpu=cortex-m33 -mthumb -mfloat-abi=soft -O1 -ffreestanding -fno-builtin -nostdlib -Wall -Wextra"
arm-none-eabi-gcc $flags -c "$here/start.S" -o "$work/start.o"
arm-none-eabi-gcc $flags -c "$here/protection.c" -o "$work/protection.o"
arm-none-eabi-gcc $flags -T "$here/link.ld" "$work/start.o" "$work/protection.o" -o "$work/protection.elf" -lgcc
arm-none-eabi-objcopy -O binary "$work/protection.elf" "$work/protection.bin"
python3 "$here/mkuf2.py" "$work/protection.bin" "$here/protection.uf2"
echo "wrote $here/protection.uf2"
