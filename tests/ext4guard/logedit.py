#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
"""Damage the log of an ext4 image in one chosen way (tests/ext4guard/run.sh).
logedit.py IMAGE blocks              the filesystem blocks the log's tags name
logedit.py IMAGE nocommit SEQ        the commit block of transaction SEQ is not there
logedit.py IMAGE badblock            one byte of the first logged block differs
logedit.py IMAGE revokesum           the revoke block's checksum is wrong
logedit.py IMAGE revokelen N         the revoke block says it is N bytes long (checksum right)
logedit.py IMAGE instead BLOCK FILE  the first logged block is FILE's contents, for BLOCK
logedit.py IMAGE feature BIT         the log's superblock has an incompatible feature more"""
import struct, subprocess, sys

MAGIC = 0xC03B3998
TAB = []
for i in range(256):
    c = i
    for _ in range(8):
        c = c >> 1 ^ (0x82F63B78 if c & 1 else 0)
    TAB.append(c)

def crc(c, data):
    for b in data:
        c = TAB[(c ^ b) & 255] ^ c >> 8
    return c

img, what = sys.argv[1], sys.argv[2]
def dbg(cmd):
    return subprocess.run(["debugfs", "-R", cmd, img], capture_output=True, text=True).stdout
f = open(img, "r+b")
f.seek(1024 + 24)
bs = 1024 << struct.unpack("<I", f.read(4))[0]
def phys(n):
    return int(dbg("bmap <8> %d" % n).split()[0]) * bs
def get(n):
    f.seek(phys(n)); return bytearray(f.read(bs))
def put(n, b):
    f.seek(phys(n)); f.write(b)

sb = get(0)
incompat = struct.unpack_from(">I", sb, 0x28)[0]
v3, b64 = incompat & 0x10, incompat & 2
seed = crc(0xFFFFFFFF, sb[0x30:0x40])
pos, seq = struct.unpack_from(">I", sb, 0x1C)[0], struct.unpack_from(">I", sb, 0x18)[0]
log = []                                   # (position, type, sequence, [(tag's block, position of its copy)])
while True:
    b = get(pos)
    magic, typ, s = struct.unpack_from(">III", b)
    if magic != MAGIC or s != seq: break
    tags, at = [], pos
    if typ == 1:
        off = 12
        while True:
            lo, = struct.unpack_from(">I", b, off)
            fl, = struct.unpack_from(">H", b, off + 6)
            hi = struct.unpack_from(">I", b, off + 8)[0] if b64 else 0
            pos += 1
            tags.append((hi << 32 | lo, pos))
            off += 16 if v3 else 12 if b64 else 8
            if not fl & 2: off += 16
            if fl & 8: break
    log.append((at, typ, s, tags))
    if typ == 2: seq += 1
    pos += 1
if not log: sys.exit("logedit: no pending log")

def tail(b):                               # a descriptor's or revoke block's checksum
    b[bs - 4:] = b"\0\0\0\0"
    b[bs - 4:] = struct.pack(">I", crc(seed, b))

if what == "blocks":
    print(*sorted({t for r in log for t, _ in r[3]}))
elif what == "nocommit":
    n, = [r[0] for r in log if r[1] == 2 and r[2] == int(sys.argv[3])]
    put(n, bytes(bs))
elif what == "badblock":
    n = [r for r in log if r[3]][0][3][0][1]
    b = get(n); b[100] ^= 0xFF; put(n, b)
elif what in ("revokesum", "revokelen"):
    n = [r[0] for r in log if r[1] == 5][0]
    b = get(n)
    if what == "revokesum": b[bs - 1] ^= 0xFF
    else:
        struct.pack_into(">I", b, 12, int(sys.argv[3])); tail(b)
    put(n, b)
elif what == "instead":
    d = [r for r in log if r[3]][0]
    data = open(sys.argv[4], "rb").read(bs)
    put(d[3][0][1], data)
    b = get(d[0])
    struct.pack_into(">I", b, 12, int(sys.argv[3]))
    if b64: struct.pack_into(">I", b, 20, 0)
    struct.pack_into(">I", b, 24, crc(crc(seed, struct.pack(">I", d[2])), data))   # a v3 tag's
    tail(b); put(d[0], b)
elif what == "feature":
    struct.pack_into(">I", sb, 0x28, incompat | int(sys.argv[3], 0))
    sb[0xFC:0x100] = b"\0\0\0\0"
    sb[0xFC:0x100] = struct.pack(">I", crc(0xFFFFFFFF, sb[:1024]))
    put(0, sb)
else: sys.exit(__doc__)
