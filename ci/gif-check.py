#!/usr/bin/env python3
# Checks a GIF that --gif recorded of tests/lcd: decodes it with a decoder of its own, so CI needs no
# imaging library, and looks for the pictures the firmware draws, in order and 100 ms apart.
#   ci/gif-check.py FILE.gif RUN_MS
import struct
import sys

W = H = 320


def sub_blocks(data, pos):
    out = bytearray()
    while data[pos]:
        out += data[pos + 1:pos + 1 + data[pos]]
        pos += 1 + data[pos]
    return bytes(out), pos + 1


def lzw_decode(raw, min_size, count):
    clear, eoi = 1 << min_size, (1 << min_size) + 1
    size, table, prev, out = min_size + 1, None, None, bytearray()
    bitpos, total = 0, len(raw) * 8
    while bitpos + size <= total:
        code = int.from_bytes(raw[bitpos // 8:bitpos // 8 + 3], "little") >> (bitpos % 8) & ((1 << size) - 1)
        bitpos += size
        if code == clear:
            table = [bytes([i]) for i in range(clear)] + [b"", b""]
            size, prev = min_size + 1, None
            continue
        if code == eoi:
            break
        if prev is None:
            entry = table[code]
        elif code < len(table):
            entry = table[code]
            if len(table) < 4096:
                table.append(prev + entry[:1])
        elif code == len(table):
            entry = prev + prev[:1]
            table.append(entry)
        else:
            raise ValueError(f"code {code} is past the table's {len(table)} entries")
        out += entry
        # The decoder adds each entry a code late, so the width grows once the table fills it.
        if len(table) == 1 << size and size < 12:
            size += 1
        prev = entry
    if len(out) != count:
        raise ValueError(f"{len(out)} pixels where the frame has {count}")
    return out


def frames(data):
    """Yields (start in hundredths of a second, delay, the picture shown) for each frame."""
    if data[:6] != b"GIF89a":
        raise ValueError("not a GIF89a file")
    w, h, flags = struct.unpack("<HHB", data[6:11])
    if (w, h) != (W, H):
        raise ValueError(f"{w}x{h}, not {W}x{H}")
    pos = 13 + (3 << ((flags & 7) + 1) if flags & 0x80 else 0)
    canvas = [(0, 0, 0)] * (W * H)
    t, delay, transparent, looped = 0, 0, None, False
    while True:
        kind = data[pos]
        pos += 1
        if kind == 0x3B:
            break
        if kind == 0x21:
            label = data[pos]
            body, pos = sub_blocks(data, pos + 1)
            if label == 0xF9:
                delay = body[1] | body[2] << 8
                transparent = body[3] if body[0] & 1 else None
            elif label == 0xFF and body.startswith(b"NETSCAPE2.0"):
                looped = True
            continue
        if kind != 0x2C:
            raise ValueError(f"unexpected block 0x{kind:02x} at byte {pos - 1}")
        x, y, fw, fh, flags = struct.unpack("<HHHHB", data[pos:pos + 9])
        pos += 9
        if not flags & 0x80 or flags & 0x40:
            raise ValueError("a frame without its own colour table, or interlaced")
        n = 1 << ((flags & 7) + 1)
        table = [tuple(data[pos + 3 * i:pos + 3 * i + 3]) for i in range(n)]
        pos += 3 * n
        min_size = data[pos]
        raw, pos = sub_blocks(data, pos + 1)
        if x + fw > W or y + fh > H:
            raise ValueError("a frame reaches past the screen")
        pixels = lzw_decode(raw, min_size, fw * fh)
        for j in range(fh):
            for i in range(fw):
                p = pixels[j * fw + i]
                if p != transparent:
                    canvas[(y + j) * W + x + i] = table[p]
        yield t, delay, list(canvas)
        t += delay
    if not looped:
        raise ValueError("no NETSCAPE2.0 loop block")


def solid(img):
    return img[0] if all(p == img[0] for p in img) else None


def square_on(img, x0, y0):
    """The colours of a 40x40 square at x0, y0 and of everything else, if each is one colour."""
    inside, outside = set(), set()
    for y in range(H):
        for x in range(W):
            (inside if x0 <= x < x0 + 40 and y0 <= y < y0 + 40 else outside).add(img[y * W + x])
    return (inside.pop(), outside.pop()) if len(inside) == 1 and len(outside) == 1 else None


def reddish(c):
    return c[0] > 150 and c[1] < 60 and c[2] < 60


def whitish(c):
    return min(c) > 150


def main():
    data = open(sys.argv[1], "rb").read()
    run_cs = int(sys.argv[2]) // 10
    seen = {}
    total = 0
    for t, delay, img in frames(data):
        total = t + delay
        c = solid(img)
        if "noise" not in seen and len(set(img)) >= 64:
            seen["noise"] = t
        elif c and reddish(c):
            seen.setdefault("red", t)
        elif c and c[2] > 150 and c[0] < 60:
            seen.setdefault("blue", t)
        else:
            for name, x0, y0 in (("square", 20, 30), ("moved", 200, 220)):
                s = square_on(img, x0, y0)
                if s and whitish(s[0]) and reddish(s[1]):
                    seen.setdefault(name, t)
    order = ["noise", "red", "square", "moved", "blue"]
    missing = [n for n in order if n not in seen]
    if missing:
        sys.exit(f"FAIL: no frame shows {', '.join(missing)}; found {seen}")
    times = [seen[n] for n in order]
    if times != sorted(times):
        sys.exit(f"FAIL: the pictures come out of order: {seen}")
    gaps = [(times[i + 1] - times[i]) * 10 for i in range(1, 3)]
    if not all(80 <= g <= 120 for g in gaps):
        sys.exit(f"FAIL: red, square and moved should be 100 ms apart, not {gaps} ms: {seen}")
    if abs(total - run_cs) > 2:
        sys.exit(f"FAIL: the frames last {total * 10} ms of a {run_cs * 10} ms run")
    print(f"ok: {', '.join(f'{n} at {seen[n] * 10} ms' for n in order)}, {total * 10} ms in all, {len(data)} bytes")


if __name__ == "__main__":
    main()
