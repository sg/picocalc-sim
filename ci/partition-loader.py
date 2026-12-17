#!/usr/bin/env python3
# Makes a stand-in for uf2loader's first stage on the RP2350, which keeps its partition table in a
# second block of its block loop, beyond the first 4 KB of flash, and checks that an app written
# over it went into the app partition the table defines and left the loader as it was.
#   ci/partition-loader.py make LOADER_UF2
#   ci/partition-loader.py check FLASH_IMAGE LOADER_UF2 APP_UF2
import struct
import sys

XIP_BASE = 0x10000000
FAMILY_ABSOLUTE = 0xE48BFF57
FAMILY_RP2350_ARM_S = 0xE48BFF59
BLOCK_START = 0xFFFFDED3
BLOCK_END = 0xAB123579
LOADER_SIZE = 0x2000
APP_START = 0x2000
SECOND_BLOCK = 0x1800


def words(*ws):
    return struct.pack("<%dI" % len(ws), *[w & 0xFFFFFFFF for w in ws])


def loader_image():
    img = bytearray(b"\xff" * LOADER_SIZE)
    # A DATA image type makes the first block a valid IMAGE_DEF that the ROM will not try to run,
    # so with nothing bootable at the start of flash it boots the app partition.
    image_type = 0x42 | (1 << 8) | (0x0002 << 16)
    first = words(BLOCK_START, image_type, 0xFF | (1 << 8), SECOND_BLOCK, BLOCK_END)
    # One partition from 0x2000 to the end of 4 MB of flash, readable and writable by everything,
    # taking Arm, RISC-V and Non-secure Arm images, as uf2loader's App partition does.
    loc = (APP_START >> 12) | (((0x400000 >> 12) - 1) << 13)
    table = words(0x0A | (4 << 8) | (1 << 24), 0xD4008000, loc, 0xFC0E0000)
    second = words(BLOCK_START) + table + words(0xFF | (4 << 8), -SECOND_BLOCK, BLOCK_END)
    img[0 : len(first)] = first
    img[SECOND_BLOCK : SECOND_BLOCK + len(second)] = second
    return bytes(img)


def write_uf2(path, data, family):
    n = len(data) // 256
    out = bytearray()
    for i in range(n):
        hdr = struct.pack("<8I", 0x0A324655, 0x9E5D5157, 0x2000, XIP_BASE + i * 256, 256, i, n, family)
        out += hdr + data[i * 256 : (i + 1) * 256] + b"\0" * 220 + struct.pack("<I", 0x0AB16F30)
    open(path, "wb").write(out)


def read_uf2(path, family):
    d = open(path, "rb").read()
    blocks = {}
    for i in range(0, len(d), 512):
        _, _, _, addr, size, _, _, fam = struct.unpack("<8I", d[i : i + 32])
        if fam == family:
            blocks[addr] = d[i + 32 : i + 32 + size]
    return blocks


def check(flash_path, loader_path, app_path):
    flash = open(flash_path, "rb").read()
    problems = []
    for addr, data in read_uf2(loader_path, FAMILY_ABSOLUTE).items():
        off = addr - XIP_BASE
        if flash[off : off + len(data)] != data:
            problems.append("the loader was overwritten at flash offset 0x%x" % off)
            break
    app = read_uf2(app_path, FAMILY_RP2350_ARM_S)
    if not app:
        problems.append("%s holds no Arm image for the RP2350" % app_path)
    for addr, data in app.items():
        off = APP_START + addr - XIP_BASE
        if flash[off : off + len(data)] != data:
            problems.append("the app is not in its partition at flash offset 0x%x" % off)
            break
    if problems:
        print("; ".join(problems))
    return not problems


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "make":
        write_uf2(sys.argv[2], loader_image(), FAMILY_ABSOLUTE)
    elif len(sys.argv) == 5 and sys.argv[1] == "check":
        sys.exit(0 if check(sys.argv[2], sys.argv[3], sys.argv[4]) else 1)
    else:
        print("usage: partition-loader.py make LOADER_UF2 | check FLASH_IMAGE LOADER_UF2 APP_UF2", file=sys.stderr)
        sys.exit(2)
