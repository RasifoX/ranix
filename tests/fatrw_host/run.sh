#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# kernel/fs/fat.c run natively against filesystem images, then held to
# dosfstools: after its writes fsck.vfat -n must find nothing. FAT12, FAT16 and
# FAT32 images from mkfs.vfat (512-byte and larger clusters), a disk-full run
# on FAT12 and FAT16; and userspace/test_fatrw.c, the same operations through
# the C library, on a scratch directory of the host.
# FATRW_ASAN=1 builds the driver with AddressSanitizer. Needs dosfstools; SKIP
# without. TMPDIR: where the images go.
set -e
D=$(cd "$(dirname "$0")" && pwd)
T=$(cd "$D/../.." && pwd)
PATH=$PATH:/usr/sbin:/sbin
for t in mkfs.vfat fsck.vfat; do
	command -v $t >/dev/null 2>&1 || { echo "fatrw: SKIP (no $t)"; exit 0; }
done
case $(uname -m) in
	x86_64|amd64) A=x86_64 ;;
	aarch64|arm64) A=aarch64 ;;
	*) echo "fatrw: SKIP (no kernel headers for $(uname -m))"; exit 0 ;;
esac
O=$(mktemp -d)
trap 'rm -rf "$O"' EXIT
CC=${CC:-cc}
SAN=
[ -z "$FATRW_ASAN" ] && [ "$1" != --asan ] || SAN="-fsanitize=address -fno-omit-frame-pointer"
export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0}   # the driver keeps its mount until the process ends

# the driver as the kernel builds it: its own headers, freestanding
sh "$T/scripts/genconfig.sh" "$T/defconfig" "$O/inc/generated/autoconf.h" "$O/auto.conf"
K="-std=gnu11 -ffreestanding -nostdinc -O1 -g -fno-strict-aliasing -w $SAN -I$T/include -I$T/drivers -I$T -I$T/arch/$A/include -I$O/inc"
for f in kernel/fs/fat.c tests/fatrw_host/kstubs.c tests/fatrw_host/scenario.c; do
	$CC $K -c "$T/$f" -o "$O/$(basename "$f" .c).o"
done
$CC -std=gnu11 -O1 -g -Wall $SAN -c "$D/hostio.c" -o "$O/hostio.o"
$CC $SAN "$O"/fat.o "$O"/kstubs.o "$O"/scenario.o "$O"/hostio.o -o "$O/fatrw"

fails=0
variant() {   # name mode mkfs-args...
	name=$1 mode=$2; shift 2
	img="$O/$name.img"
	rm -f "$img"
	if ! mkfs.vfat "$@" -C "$img" "$SIZE" >/dev/null 2>&1; then echo "[$name] skipped: mkfs.vfat $* not supported here"; return 0; fi
	fsck.vfat -n "$img" >/dev/null 2>&1 || { echo "FAIL: $name: fsck.vfat on the new image"; fails=$((fails + 1)); return 0; }
	# the state of a volume the last user did not unmount, and a free count gone stale
	if [ -n "$DIRTY" ]; then printf '\001' | dd of="$img" bs=1 seek=65 conv=notrunc 2>/dev/null; printf '\005\000\000\000' | dd of="$img" bs=1 seek=1000 conv=notrunc 2>/dev/null; fi
	echo "[$name]"
	if ! "$O/fatrw" "$img" "$mode"; then fails=$((fails + 1)); return 0; fi
	fsck.vfat -n "$img" > "$O/fsck.out" 2>&1 && rc=0 || rc=$?
	if [ -n "$DIRTY" ]; then
		grep -q "Dirty bit is set" "$O/fsck.out" && ! grep -qi "free cluster" "$O/fsck.out" && rc=0 || rc=9
	fi
	if [ $rc -ne 0 ]; then
		echo "FAIL: $name: fsck.vfat -n exit $rc:"; sed 's/^/  /' "$O/fsck.out"; fails=$((fails + 1)); return 0
	fi
	echo "  fsck.vfat -n: exit 0 ($(tail -n 1 "$O/fsck.out"))"
}

SIZE=6000   variant fat12        rw   -F 12 -s 4
SIZE=40000  variant fat16        rw   -F 16
SIZE=16384  variant fat16-512    rw   -F 16 -s 1
SIZE=66000  variant fat32-512    rw   -F 32 -s 1
DIRTY=1 SIZE=66000 variant fat32-dirty rw -F 32 -s 1
DIRTY=
SIZE=300000 variant fat32-4k     rw   -F 32 -s 8
SIZE=800    variant fat12-full   full -F 12 -s 1
SIZE=6000   variant fat16-full   full -F 16 -s 1

# the same operations through the C library, on a scratch directory
$CC -std=gnu11 -O2 -Wall -o "$O/test_fatrw" "$T/userspace/test_fatrw.c"
mkdir "$O/dir"
"$O/test_fatrw" "$O/dir" | tail -n 1 | grep -q '^OK' || { echo "FAIL: test_fatrw on the host"; fails=$((fails + 1)); }

if [ $fails -ne 0 ]; then echo "fatrw: $fails FAILED"; exit 1; fi
echo "fatrw: OK"
