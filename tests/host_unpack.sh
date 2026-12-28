#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# The decoders of kernel/lib/unpack.h against the programs that make such
# streams, in one piece and in many, and with damaged copies of the streams and
# of a cpio archive, built with the address and undefined behaviour sanitizers.
# A program that is not installed is left out.
#   host_unpack.sh [COUNT]     COUNT: damaged copies of each (300)
set -u
cd "$(dirname "$0")/.."
N=${1:-300}
W=$(mktemp -d "${TMPDIR:-/tmp}/unpack.XXXXXX"); trap 'rm -rf "$W"' EXIT
${CC:-cc} -std=gnu11 -O2 -g -Wall -Wextra -DHOST_TEST -Iinclude -fsanitize=address,undefined -fno-sanitize-recover=all \
	-o "$W/unpack" tests/host_unpack.c kernel/lib/{unpack,window,inflate,zstd,xz,lz4_legacy,xxh64,crc32,sha256,cpio}.c || exit 1
python3 - "$W" <<'P' || exit 1
import random, sys
r = random.Random(7)
def mixed(n):
    b = bytearray()
    while len(b) < n:
        k = r.randrange(4)
        if k == 0: b += bytes([r.randrange(256)]) * r.randrange(2000)
        elif k == 1: b += b' '.join(r.choice([b'flow', b'kernel', b'razorbill', b'page', b'the']) for _ in range(r.randrange(500)))
        elif k == 2: b += r.randbytes(r.randrange(2000))
        elif b: a = r.randrange(len(b)); b += b[a:a + r.randrange(9000)]
    return bytes(b[:n])
for name, data in (('empty', b''), ('one', b'x'), ('zeros', bytes(5 << 20)), ('noise', r.randbytes(300000)), ('small', mixed(9000)), ('big', mixed(3 << 20))):
    open(f'{sys.argv[1]}/{name}.raw', 'wb').write(data)
def member(name, data, mode=0o100644):
    n = name.encode() + b'\0'
    h = b'070702' + b''.join(b'%08X' % x for x in (1, mode, 0, 0, 1, 0, len(data), 8, 1, 0, 0, len(n), sum(data) & 0xffffffff)) + n
    return h + bytes(-len(h) % 4) + data + bytes(-len(data) % 4)
a = member('dir', b'', 0o40755) + b''.join(member('dir/%d' % i, mixed(r.randrange(900))) for i in range(40)) + member('TRAILER!!!', b'')
open(sys.argv[1] + '/a.cpio', 'wb').write(a + bytes(60) + a)
P
rc=0 streams=0
while read -r cmd; do
	command -v "${cmd%% *}" >/dev/null || { echo "[unpack] ${cmd%% *} is not installed"; continue; }
	for raw in empty one zeros noise small big; do
		# two streams in one file, as cat would join them
		{ $cmd < "$W/$raw.raw"; $cmd < "$W/small.raw"; } > "$W/z" 2>/dev/null
		cat "$W/$raw.raw" "$W/small.raw" > "$W/want"
		for piece in "" "-s 9" "-s 5000"; do
			"$W/unpack" $piece "$W/z" | cmp - "$W/want" || { echo "FAIL: $cmd, $raw, $piece"; rc=1; }
		done
		streams=$((streams + 1))
	done
	$cmd < "$W/small.raw" > "$W/small" 2>/dev/null
	"$W/unpack" -d "$N" 5 "$W/small" > "$W/log" 2>&1 || { echo "FAIL: damaged: $cmd"; tail -20 "$W/log"; rc=1; }
	"$W/unpack" -r 12 5 "$W/z" > "$W/log" 2>&1 || { echo "FAIL: a refused write: $cmd"; tail -20 "$W/log"; rc=1; }
done <<'C'
gzip -1n
gzip -6n
gzip -9n
zstd -q -1
zstd -q -3
zstd -q -9
zstd -q -19
zstd -q --ultra -22
zstd -q -5 --no-check
zstd -q -3 --long=27
xz -0 --check=crc32
xz -6
xz -9e --check=sha256
xz -3 --check=none
xz -1 --block-size=70000
xz -2 -T2 --block-size=400000
xz --lzma2=preset=6,lc=0,lp=2,pb=0
xz --lzma2=preset=6,lc=1,lp=3,pb=4,dict=64KiB
lz4 -l -q -1
lz4 -l -q -9
C
"$W/unpack" -c "$N" 5 "$W/a.cpio" > "$W/log" 2>&1 || { echo "FAIL: damaged cpio"; tail -20 "$W/log"; rc=1; }
[ $rc = 0 ] && echo "[unpack] PASS: $streams streams" || echo "[unpack] FAIL"
exit $rc
