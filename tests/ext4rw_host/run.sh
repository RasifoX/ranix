#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# kernel/fs/ext2.c run natively against filesystem images, then held to e2fsprogs:
# after its writes e2fsck -fn must find nothing and tests/host_ext4csum.c must
# match every metadata checksum. Images from mkfs.ext4 (metadata_csum, 1k and
# 4k blocks, a checksum seed, the orphan file if this mkfs has it), ext4
# without checksums, ext3; and two that must stay read-only and untouched.
# Needs e2fsprogs; SKIP without. TMPDIR: where the images go.
set -e
D=$(cd "$(dirname "$0")" && pwd)
T=$(cd "$D/../.." && pwd)
for t in mkfs.ext4 mkfs.ext3 debugfs e2fsck; do
	command -v $t >/dev/null 2>&1 || { echo "ext4rw: SKIP (no $t)"; exit 0; }
done
case $(uname -m) in
	x86_64|amd64) A=x86_64 ;;
	aarch64|arm64) A=aarch64 ;;
	*) echo "ext4rw: SKIP (no kernel headers for $(uname -m))"; exit 0 ;;
esac
O=$(mktemp -d)
trap 'rm -rf "$O"' EXIT
CC=${CC:-cc}

# the driver as the kernel builds it: its own headers, freestanding
sh "$T/scripts/genconfig.sh" "$T/defconfig" "$O/inc/generated/autoconf.h" "$O/auto.conf"
K="-std=gnu11 -ffreestanding -nostdinc -O1 -g -fno-strict-aliasing -w -I$T/include -I$T/drivers -I$T -I$T/arch/$A/include -I$O/inc"
for f in kernel/fs/ext2.c kernel/fs/ext4_csum.c kernel/lib/crc32c.c tests/ext4rw_host/kstubs.c tests/ext4rw_host/scenario.c; do
	$CC $K -c "$T/$f" -o "$O/$(basename "$f" .c).o"
done
$CC -std=gnu11 -O1 -g -Wall -c "$D/hostio.c" -o "$O/hostio.o"
$CC "$O"/ext2.o "$O"/ext4_csum.o "$O"/crc32c.o "$O"/kstubs.o "$O"/scenario.o "$O"/hostio.o -o "$O/ext4rw"
$CC -std=gnu11 -O2 -Wall -DHOST_TEST -I"$T" -I"$T/include" "$T/tests/host_ext4csum.c" "$T/kernel/fs/ext4_csum.c" \
	"$T/kernel/lib/crc32c.c" -o "$O/ext4csum"

# what Linux leaves on a disk: an extent file with an xattr block, symlinks, a
# directory with extents, an htree directory (e2fsck -D builds the index)
awk 'BEGIN { for (i = 0; i < 12000; i++) printf "linux data line %06d\n", i }' > "$O/data"
awk 'BEGIN { for (i = 0; i < 300; i++) printf "v" }' > "$O/val"
echo small > "$O/small"
# (debugfs's write and mknod take a name, not a path: cd first)
{
	echo "mkdir linux"
	echo "cd linux"
	echo "write $O/data file"
	echo "ea_set -f $O/val file user.big"
	echo "symlink fast short"
	echo "symlink slow /a/target/long/enough/for/a/block/of/its/own/and/then/some/more/x"
	echo "mkdir dir"
	echo "cd dir"
	i=0; while [ $i -lt 20 ]; do printf 'write %s g%03d\n' "$O/small" $i; i=$((i + 1)); done
	echo "cd /"
	echo "mkdir big"
	echo "cd big"
	echo "mkdir sub"
	i=0; while [ $i -lt 400 ]; do printf 'mknod entry-with-a-longish-name-%04d p\n' $i; i=$((i + 1)); done
	echo "cd /"
} > "$O/populate"

fails=0
fsck_clean() {   # image what
	if ! e2fsck -fn "$1" > "$O/fsck.out" 2>&1; then
		echo "FAIL: $2: e2fsck -fn:"; sed 's/^/  /' "$O/fsck.out"; fails=$((fails + 1)); return 1
	fi
}
variant() {   # name mode mkfs-command...
	name=$1 mode=$2; shift 2
	img="$O/$name.img"
	if ! "$@" "$img" 64M >/dev/null 2>&1; then echo "[$name] skipped: $* not supported here"; return 0; fi
	debugfs -w -f "$O/populate" "$img" >/dev/null 2>&1
	e2fsck -fyD "$img" >/dev/null 2>&1 || [ $? -eq 1 ]
	fsck_clean "$img" "$name before" || return 0
	echo "[$name]"
	if ! "$O/ext4rw" "$img" "$mode"; then fails=$((fails + 1)); return 0; fi
	fsck_clean "$img" "$name after the driver" || return 0
	if [ "$mode" != ro ] && dumpe2fs -h "$img" 2>/dev/null | grep -q metadata_csum; then
		"$O/ext4csum" "$img" | tail -n 1 | grep -q "^ext4csum: OK" || { "$O/ext4csum" "$img"; fails=$((fails + 1)); return 0; }
		echo "  every checksum matches (host_ext4csum)"
	fi
	echo "  e2fsck -fn: clean"
}

variant ext4-1k       csum  mkfs.ext4 -q -F -b 1024
variant ext4-4k       csum  mkfs.ext4 -q -F -b 4096
variant ext4-seed     csum  mkfs.ext4 -q -F -b 1024 -O metadata_csum_seed
variant ext4-orphanfile csum mkfs.ext4 -q -F -b 1024 -O orphan_file,metadata_csum_seed
variant ext4-nocsum   plain mkfs.ext4 -q -F -b 1024 -O ^metadata_csum,^uninit_bg
variant ext3          plain mkfs.ext3 -q -F -b 1024
variant ext4-quota    ro    mkfs.ext4 -q -F -b 1024 -O quota
variant ext4-uninitbg ro    mkfs.ext4 -q -F -b 1024 -O ^metadata_csum,uninit_bg

if [ $fails -ne 0 ]; then echo "ext4rw: $fails FAILED"; exit 1; fi
echo "ext4rw: OK"
