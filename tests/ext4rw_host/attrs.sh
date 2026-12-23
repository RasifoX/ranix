#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# Extended attributes of ext2/3/4 (kernel/fs/ext2.c, ext4_xattr.c) run natively
# against images, in the inode, in a block and in a block two files share. What
# debugfs wrote the driver must read, what the driver wrote debugfs must; after
# every stage (xattrs.c) e2fsck -fn finds nothing and every checksum matches.
# The filesystems share nothing and are done at the same time.
# Needs e2fsprogs; SKIP without. ASAN=1: under AddressSanitizer.
set -e
D=$(cd "$(dirname "$0")" && pwd)
T=$(cd "$D/../.." && pwd)
for t in mkfs.ext4 debugfs e2fsck; do
	command -v $t >/dev/null 2>&1 || { echo "ext4attrs: SKIP (no $t)"; exit 0; }
done
case $(uname -m) in
	x86_64|amd64) A=x86_64 CRC="kernel/lib/crc32c.c arch/x86_64/crc32c.c" ;;
	aarch64|arm64) A=aarch64 CRC=kernel/lib/crc32c.c ;;
	*) echo "ext4attrs: SKIP (no kernel headers for $(uname -m))"; exit 0 ;;
esac
O=$(mktemp -d)
if [ -n "$KEEP" ]; then echo "ext4attrs: images kept in $O"; else trap 'rm -rf "$O"' EXIT; fi
CC=${CC:-cc}
SAN=
if [ -n "$ASAN" ]; then SAN="-fsanitize=address -fno-omit-frame-pointer"; ASAN_OPTIONS=detect_leaks=0; export ASAN_OPTIONS; fi
sh "$T/scripts/genconfig.sh" "$T/defconfig" "$O/inc/generated/autoconf.h" "$O/auto.conf"
K="-std=gnu11 -ffreestanding -nostdinc -O1 -g -fno-strict-aliasing -w -I$T/include -I$T/drivers -I$T -I$T/arch/$A/include -I$O/inc"
objs=
for f in kernel/fs/ext2.c kernel/fs/ext4_csum.c kernel/fs/ext4_xattr.c kernel/lib/acl.c $CRC \
         tests/ext4rw_host/kstubs.c \
         tests/ext4rw_host/scenario.c tests/ext4rw_host/extents.c tests/ext4rw_host/xattrs.c; do
	o="$O/$(echo "$f" | tr / _ | sed "s/[.]c$//").o"
	$CC $K $SAN -c "$T/$f" -o "$o"
	objs="$objs $o"
done
$CC -std=gnu11 -O1 -g -Wall $SAN -c "$D/hostio.c" -o "$O/hostio.o"
$CC $SAN -Wl,--wrap=crc32c_update $objs "$O/hostio.o" -o "$O/ext4rw"
$CC -std=gnu11 -O2 -w -DHOST_TEST -I"$T" -I"$T/include" "$T/tests/host_ext4csum.c" "$T/kernel/fs/ext4_csum.c" \
	"$T/kernel/lib/crc32c.c" -o "$O/ext4csum"
awk 'BEGIN { for (i = 0; i < 300; i++) printf "v" }' > "$O/val"
echo small > "$O/small"

bad() { echo "FAIL: [$name] $*"; exit 1; }
sound() {   # image what: e2fsck finds nothing and every checksum matches
	e2fsck -fn "$1" > "$W/fsck.out" 2>&1 || { sed 's/^/  /' "$W/fsck.out"; bad "$2: e2fsck -fn"; }
	if dumpe2fs -h "$1" 2>/dev/null | grep -q metadata_csum; then
		"$O/ext4csum" "$1" | tail -n 1 | grep -q "^ext4csum: OK" || { "$O/ext4csum" "$1" | tail -n 5; bad "$2: checksums"; }
	fi
}
stage() {   # image stage
	"$O/ext4rw" "$1" "attr:$2" > "$W/drv.out" 2>&1 || { head -n 25 "$W/drv.out" | sed 's/^/  /'; bad "stage $2"; }
	sound "$1" "after $2"
}
fs() {   # name mkfs-command...: one filesystem, all stages
	name=$1; shift
	W="$O/$name"; mkdir -p "$W/model"
	export EXT4RW_MODELDIR="$W/model"
	img="$W/img"
	"$@" "$img" 32M >/dev/null 2>&1 || { echo "[$name] skipped: $* not supported here"; return 0; }
	printf 'mkdir linux\ncd linux\nwrite %s file\nea_set -f %s file user.big\n' "$O/small" "$O/val" > "$W/cmds"
	debugfs -w -f "$W/cmds" "$img" >/dev/null 2>&1
	sound "$img" "as debugfs left it"
	stage "$img" linux
	debugfs -R "ea_get -f $W/ea /linux/file user.big" "$img" >/dev/null 2>&1
	cmp -s "$W/ea" "$O/val" || bad "debugfs no longer reads its own attribute"
	stage "$img" random
	n=0
	for m in "$W"/model/*; do
		p=$(basename "$m")
		rm -f "$W/ea"
		debugfs -R "ea_get -f $W/ea /${p%%=*} ${p#*=}" "$img" >/dev/null 2>&1
		[ -s "$m" ] || [ -s "$W/ea" ] || continue   # an empty value: debugfs writes no file
		cmp -s "$m" "$W/ea" || bad "debugfs reads another ${p#*=} on /${p%%=*}"
		n=$((n + 1))
	done
	[ $n -gt 10 ] || bad "only $n attributes to compare"
	stage "$img" acl
	# debugfs reads the disk's version 1 and gives version 2, without the ids of the
	# entries that have none
	debugfs -R "ea_get -f $W/ea /inh/f system.posix_acl_access" "$img" >/dev/null 2>&1
	[ "$(od -An -v -tx1 "$W/ea" | tr -d ' \n')" = 0200000001000600000000000200070007000000040005000000000010000400000000002000000000000000 ] || bad "/inh/f's ACL on the disk: $(od -An -tx1 "$W/ea")"
	also=
	# One block for two files: debugfs shares none, so its own is given to a second
	# file and counted twice (without checksums only: it cannot redo them).
	if ! dumpe2fs -h "$img" 2>/dev/null | grep -q metadata_csum; then
		printf 'write %s s1\nwrite %s s2\nea_set -f %s s1 user.big\n' "$O/small" "$O/small" "$O/val" > "$W/cmds"
		debugfs -w -f "$W/cmds" "$img" >/dev/null 2>&1
		b=$(debugfs -R "stat s1" "$img" 2>/dev/null | sed -n 's/.*File ACL: \([0-9]*\).*/\1/p')
		s=$(debugfs -R "stat s1" "$img" 2>/dev/null | sed -n 's/.*Blockcount: \([0-9]*\).*/\1/p')
		printf 'sif s2 file_acl %s\nsif s2 blocks %s\nzap_block -o 4 -l 1 -p 2 %s\n' "$b" "$s" "$b" > "$W/cmds"
		debugfs -w -f "$W/cmds" "$img" >/dev/null 2>&1
		sound "$img" "with a shared block"
		stage "$img" shared
		also=", a shared block split"
		if dumpe2fs -h "$img" 2>/dev/null | grep -q "^Inode size:.*256"; then
			printf 'write %s e0\nwrite %s e28\nsif e0 extra_isize 0\nsif e28 extra_isize 28\n' "$O/small" "$O/small" > "$W/cmds"
			debugfs -w -f "$W/cmds" "$img" >/dev/null 2>&1
			stage "$img" old
			[ "$(debugfs -R "ea_get /e28 user.first" "$img" 2>/dev/null | tr -d '"')" = "user.first (3) = one" ] || bad "debugfs does not see /e28's attribute"
			also="$also, old inodes"
		fi
	fi
	"$@" "$W/small" 8M >/dev/null 2>&1
	stage "$W/small" full
	echo "[$name] linux random acl full: e2fsck clean, checksums match, debugfs reads the same $n values$also"
}

pids=
all() {   # name mkfs-command...
	(fs "$@") > "$O/$1.out" 2>&1 &
	pids="$pids $!:$1"
}
all ext4-1k     mkfs.ext4 -q -F -b 1024
all ext4-4k     mkfs.ext4 -q -F -b 4096
all ext4-seed   mkfs.ext4 -q -F -b 1024 -O metadata_csum_seed
all ext4-i512   mkfs.ext4 -q -F -b 4096 -I 512
all ext4-i128   mkfs.ext4 -q -F -b 4096 -I 128 -O ^metadata_csum,^uninit_bg
all ext4-nocsum mkfs.ext4 -q -F -b 1024 -O ^metadata_csum,^uninit_bg
all ext3        mkfs.ext3 -q -F -b 1024
all ext2        mkfs.ext2 -q -F -b 4096
fails=0
for p in $pids; do
	wait "${p%%:*}" || fails=$((fails + 1))
	cat "$O/${p#*:}.out"
done
if [ $fails -ne 0 ]; then echo "ext4attrs: $fails FAILED"; exit 1; fi
echo "ext4attrs: OK"
