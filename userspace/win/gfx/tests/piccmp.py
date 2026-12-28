#!/usr/bin/env python3
# SPDX-License-Identifier: EUPL-1.2
"""piccmp.py: compare two picture files of t_d3d11, or show one.

  piccmp.py A B [OFF]     every picture of A against the one of the same name in B:
                          pixels that differ in a channel by more than OFF (default 1)
  piccmp.py A -s OUT.png  all pictures on one sheet
"""
import struct, sys, zlib


def read(path):
    pics, data, at = {}, open(path, "rb").read(), 0
    while at < len(data):
        end = data.index(b"\n", at)
        name, w, h = data[at:end].decode().split()
        size = int(w) * int(h) * 4
        pics[name] = (int(w), int(h), data[end + 1:end + 1 + size])
        at = end + 1 + size
    return pics


def sheet(pics, out, columns=6, cell=132):
    rows = (len(pics) + columns - 1) // columns
    W, H = columns * cell, rows * cell
    img = bytearray(b"\x40\x00\x40" * (W * H))
    for i, (w, h, p) in enumerate(pics.values()):
        x0, y0 = i % columns * cell + 2, i // columns * cell + 2
        for y in range(min(h, cell - 4)):
            for x in range(min(w, cell - 4)):
                s, d = (y * w + x) * 4, ((y0 + y) * W + x0 + x) * 3
                img[d:d + 3] = p[s:s + 3]
    raw = b"".join(b"\0" + bytes(img[y * W * 3:(y + 1) * W * 3]) for y in range(H))
    chunk = lambda t, b: struct.pack(">I", len(b)) + t + b + struct.pack(">I", zlib.crc32(t + b))
    open(out, "wb").write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", W, H, 8, 2, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))
    print("%d pictures: %s" % (len(pics), " ".join(pics)))


def main():
    a = read(sys.argv[1])
    if sys.argv[2] == "-s":
        return sheet(a, sys.argv[3])
    b, off, bad = read(sys.argv[2]), int(sys.argv[3]) if len(sys.argv) > 3 else 1, 0
    for name, (w, h, p) in a.items():
        if name not in b or b[name][:2] != (w, h):
            print("%-16s missing or of another size" % name)
            bad += 1
            continue
        q = b[name][2]
        diff = [max(abs(p[i + c] - q[i + c]) for c in range(4)) for i in range(0, len(p), 4)] if p != q else [0]
        n = sum(d > off for d in diff)
        bad += n > 0
        first = next((i for i, d in enumerate(diff) if d > off), None)
        print("%-16s %s" % (name, "equal" if p == q else "within %d" % off if not n else "%d pixels differ, by up to %d; first at %d,%d: %s and %s" % (
            n, max(diff), first % w, first // w, list(p[first * 4:first * 4 + 4]), list(q[first * 4:first * 4 + 4]))))
    for name in b:
        if name not in a:
            print("%-16s only in the second file" % name)
            bad += 1
    print("%d pictures, %d different" % (len(a), bad))
    return bad != 0


sys.exit(main())
