#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# An initramfs of every shape a distribution makes, for tests/initramfsboot.sh:
#   make.py INIT OUT KIND...   KIND: gzip zstd xz lz4, a compressed archive each
# INIT is the program that runs as /init (tests/initramfs/init.c). It finds in
# /manifest what each name must be. OUT.cut, OUT.bad and OUT.bz2 are damaged or
# of a kind that is not known; the files before the fault must still be there.
import random, stat, subprocess, sys

init, out, kinds = sys.argv[1], sys.argv[2], sys.argv[3:]
want = {}                                   # path: manifest line
rnd = random.Random(1)
WHEN = 1000000000

def fnv(b):
    h = 0xcbf29ce484222325
    for c in b:
        h = ((h ^ c) * 0x100000001b3) & (2**64 - 1)
    return h

def member(name, mode, data=b'', uid=0, gid=0, nlink=1, ino=0, mtime=WHEN, rdev=(0, 0), crc=False, dev=(8, 1)):
    n = name.encode() + b'\0'
    f = [ino, mode, uid, gid, nlink, mtime, len(data), *dev, *rdev, len(n), sum(data) & 0xffffffff if crc else 0]
    h = (b'070702' if crc else b'070701') + b''.join(b'%08X' % x for x in f) + n
    h += bytes(-len(h) % 4)
    return h + data + bytes(-len(data) % 4)

def expect(path, mode, data=b'', uid=0, gid=0, nlink=1, mtime=WHEN, rdev=(0, 0), whole=None):
    target = data.decode() if stat.S_ISLNK(mode) else '-'
    want[path] = '%s %o %d %d %d %d %d %x %d %d %s\n' % (path, mode, uid, gid, nlink, mtime,
        len(data) if stat.S_ISREG(mode) else 0, fnv(data) if stat.S_ISREG(mode) else 0, *rdev, target)

def put(name, mode, data=b'', **k):
    expect(name, mode, data, **{a: b for a, b in k.items() if a not in ('crc', 'ino', 'dev')})
    return member(name, mode, data, **k)

TRAILER = member('TRAILER!!!', 0, mtime=0)
D, F, L = stat.S_IFDIR | 0o755, stat.S_IFREG | 0o644, stat.S_IFLNK | 0o777

def text(n):
    # runs, words and noise: every kind of block a compressor makes
    b = bytearray()
    while len(b) < n:
        k = rnd.randrange(4)
        if k == 0: b += bytes([rnd.randrange(256)]) * rnd.randrange(3000)
        elif k == 1: b += b' '.join(rnd.choice([b'flow', b'kernel', b'razorbill', b'page', b'the']) for _ in range(rnd.randrange(900)))
        elif k == 2: b += rnd.randbytes(rnd.randrange(5000))
        else:
            at = rnd.randrange(max(1, len(b) - 100000), len(b)) if len(b) > 1 else 0
            b += b[at:at + rnd.randrange(20000)]
    return bytes(b[:n])

# 1. what comes first in an image with microcode: a small archive, filled up to 512
early = put('kernel', D) + put('kernel/x86', D) + put('kernel/x86/ucode.bin', F, text(5000)) + TRAILER
early += bytes(-len(early) % 512)

# 2. the archive with init and one of each kind of file
data = text(70000)
a = member('.', D) + member('init', stat.S_IFREG | 0o755, open(init, 'rb').read())
a += member('dev', D) + member('proc', D) + member('sys', D)
a += put('kinds', stat.S_IFDIR | 0o750, uid=7, gid=8, mtime=WHEN + 5)
a += put('kinds/file', stat.S_IFREG | 0o4755, data, uid=1000, gid=1001, mtime=WHEN + 1)
a += put('kinds/empty', stat.S_IFREG | 0o600)
a += put('kinds/sum', F, text(3333), crc=True)
a += put('kinds/link', L, b'../kinds/file', uid=3, gid=4, mtime=WHEN + 2)
a += put('kinds/to-nowhere', L, b'/not/there')
a += put('kinds/null', stat.S_IFCHR | 0o666, rdev=(1, 3))
a += put('kinds/disk', stat.S_IFBLK | 0o640, rdev=(259, 300), gid=6)
a += put('kinds/fifo', stat.S_IFIFO | 0o622)
a += put('kinds/sock', stat.S_IFSOCK | 0o700)
a += put('kinds/sticky', stat.S_IFDIR | 0o1777)
a += put('kinds/' + 'n' * 255, F, b'long name')
a += member('kinds/slash/', D) + put('kinds/slash/in', F, b'in')
expect('kinds/slash', D)
# hard links: the data with the last name, as cpio writes them, and with the first
a += put('links', D)
for i, name in enumerate(['links/a', 'links/b', 'links/c']):
    a += member(name, F, data[:9000] if i == 2 else b'', nlink=3, ino=77)
    expect(name, F, data[:9000], nlink=3)
for i, name in enumerate(['links/x', 'links/y']):
    a += member(name, F, b'' if i else b'the first has it', nlink=2, ino=78)
    expect(name, F, b'the first has it', nlink=2)
a += member('links/other-disk', F, b'', nlink=2, ino=78, dev=(8, 2))
expect('links/other-disk', F)
a += member('links/node1', stat.S_IFCHR | 0o600, nlink=2, ino=79, rdev=(1, 5)) + member('links/node2', stat.S_IFCHR | 0o600, nlink=2, ino=79, rdev=(1, 5))
for n in ('links/node1', 'links/node2'): expect(n, stat.S_IFCHR | 0o600, nlink=2, rdev=(1, 5))
# names a later archive replaces
a += member('over', D) + member('over/file', F, b'old, and longer than the new one') + member('over/dir', D) + member('over/link', L, b'file')
a += member('over/first', F, b'one') + member('over/hole', F, bytes(20000))
a += TRAILER

# 3. right behind it, without a gap; the same numbers are other files here
b = put('over', D) + put('over/file', F, b'new') + put('over/dir', L, b'/links') + put('over/link', D) + put('over/link/in', F, b'in')
b += member('./over/first', F, b'two', nlink=2, ino=77) + member('/over/second', F, b'', nlink=2, ino=77)
expect('over/first', F, b'two', nlink=2); expect('over/second', F, b'two', nlink=2)
b += put('over/hole', F, b'filled')
b += TRAILER

def pack(kind, raw):
    cmd = {'gzip': ['gzip', '-9n'], 'zstd': ['zstd', '-q', '-19'], 'xz': ['xz', '--check=crc32'], 'lz4': ['lz4', '-l', '-q', '-c'],
           'bzip2': ['bzip2']}[kind]
    return subprocess.run(cmd, input=raw, stdout=subprocess.PIPE, check=True).stdout

# 4. the compressed ones, each with files of its own: two archives in one stream, and one in a second
image = early + bytes(4096) + a + b + bytes(516)
for k in kinds:
    big = text(3 << 20)
    one = put(k, D) + put(k + '/big', F, big) + put(k + '/small', F, k.encode()) + TRAILER + bytes(300)
    two = put(k + '/more', F, big[::-1][:200001]) + TRAILER
    image += pack(k, one + two) + pack(k, put(k + '/last', F, b'last') + TRAILER)
    image += bytes(-len(image) % 4 + 8)
whole = image + member('manifest', F, ''.join(want.values()).encode()) + TRAILER
open(out, 'wb').write(whole)

# damaged ones: init and the manifest come first, with what comes before the fault
good = early + a + b + member('manifest', F, ''.join(l for p, l in want.items() if p.split('/')[0] not in kinds).encode()) + TRAILER
open(out + '.cut', 'wb').write(good + member('late', F, bytes(100000))[:50000])
if kinds:
    p = bytearray(pack(kinds[-1], member('damaged', F, text(300000)) + TRAILER))
    p[len(p) // 2] ^= 0x10
    open(out + '.bad', 'wb').write(good + bytes(16) + p)
open(out + '.bz2', 'wb').write(good + bytes(16) + pack('bzip2', member('late', F, b'x') + TRAILER))
