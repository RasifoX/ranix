#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# kernel/fs/exfat.c run natively against filesystem images, then held to
# exfatprogs: after its writes fsck.exfat -n must find nothing. Images from
# mkfs.exfat with its default, small (4 KiB) and large (128 KiB) clusters, a
# disk-full run on small and large clusters; and userspace/test_exfatrw.c, the
# same operations through the C library, on a scratch directory of the host.
# EXFATRW_ASAN=1 (or --asan) builds the driver with AddressSanitizer. Needs
# exfatprogs; SKIP without. TMPDIR: where the images go.
set -e
D=$(cd "$(dirname "$0")" && pwd)
T=$(cd "$D/../.." && pwd)
PATH=$PATH:/usr/sbin:/sbin
for t in mkfs.exfat fsck.exfat; do
	command -v $t >/dev/null 2>&1 || { echo "exfatrw: SKIP (no $t)"; exit 0; }
done
case $(uname -m) in
	x86_64|amd64) A=x86_64 ;;
	aarch64|arm64) A=aarch64 ;;
	*) echo "exfatrw: SKIP (no kernel headers for $(uname -m))"; exit 0 ;;
esac
O=$(mktemp -d)
trap 'rm -rf "$O"' EXIT
CC=${CC:-cc}
SAN=
[ -z "$EXFATRW_ASAN" ] && [ "$1" != --asan ] || SAN="-fsanitize=address -fno-omit-frame-pointer"
export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0}   # the driver keeps its mount until the process ends

# the driver as the kernel builds it: its own headers, freestanding
sh "$T/scripts/genconfig.sh" "$T/defconfig" "$O/inc/generated/autoconf.h" "$O/auto.conf"
K="-std=gnu11 -ffreestanding -nostdinc -O1 -g -fno-strict-aliasing -w $SAN -I$T/include -I$T/drivers -I$T -I$T/arch/$A/include -I$O/inc"
for f in kernel/fs/exfat.c tests/exfatrw_host/kstubs.c tests/exfatrw_host/scenario.c; do
	$CC $K -c "$T/$f" -o "$O/$(basename "$f" .c).o"
done
$CC -std=gnu11 -O1 -g -Wall $SAN -c "$D/hostio.c" -o "$O/hostio.o"
$CC $SAN "$O"/exfat.o "$O"/kstubs.o "$O"/scenario.o "$O"/hostio.o -o "$O/exfatrw"

fails=0
variant() {   # name mode size mkfs-args...
	name=$1 mode=$2 size=$3; shift 3
	img="$O/$name.img"
	rm -f "$img"
	truncate -s "$size" "$img"
	if ! mkfs.exfat "$@" "$img" >/dev/null 2>&1; then echo "[$name] skipped: mkfs.exfat $* not supported here"; return 0; fi
	fsck.exfat -n "$img" >/dev/null 2>&1 || { echo "FAIL: $name: fsck.exfat on the new image"; fails=$((fails + 1)); return 0; }
	echo "[$name]"
	if ! "$O/exfatrw" "$img" "$mode"; then fails=$((fails + 1)); return 0; fi
	fsck.exfat -n "$img" > "$O/fsck.out" 2>&1 && rc=0 || rc=$?
	if [ $rc -ne 0 ]; then
		echo "FAIL: $name: fsck.exfat -n exit $rc:"; sed 's/^/  /' "$O/fsck.out"; fails=$((fails + 1)); return 0
	fi
	echo "  fsck.exfat -n: exit 0 ($(tail -n 1 "$O/fsck.out"))"
}

variant exfat-default rw   64M
variant exfat-4k      rw   64M  -c 4K
variant exfat-128k    rw   160M -c 128K
variant exfat-4k-keep   keep 64M -c 4K          # 300 files left for fsck to walk
variant exfat-128k-keep keep 160M -c 128K
variant exfat-4k-full   full 3M  -c 4K
variant exfat-128k-full full 20M -c 128K
variant exfat-4k-fullkeep   fullkeep 3M  -c 4K  # a full volume, left full
variant exfat-128k-fullkeep fullkeep 20M -c 128K

# the same operations through the C library, on a scratch directory
$CC -std=gnu11 -O2 -Wall -o "$O/test_exfatrw" "$T/userspace/test_exfatrw.c"
mkdir "$O/dir"
"$O/test_exfatrw" "$O/dir" | tail -n 1 | grep -q '^OK' || { echo "FAIL: test_exfatrw on the host"; fails=$((fails + 1)); }

if [ $fails -ne 0 ]; then echo "exfatrw: $fails FAILED"; exit 1; fi
echo "exfatrw: OK"
