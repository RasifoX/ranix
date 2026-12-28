#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# kernel/fs/ext2.c run natively against filesystem images, then held to e2fsprogs:
# after its writes e2fsck -fn must find nothing and tests/host_ext4csum.c must
# match every metadata checksum. Images from mkfs.ext4 (metadata_csum, 1k and
# 4k blocks, a checksum seed, the orphan file if this mkfs has it), ext4
# without checksums, without a log, ext3; and two that must stay read-only and untouched.
# Needs e2fsprogs; SKIP without. TMPDIR: where the images go.
set -e
D=$(cd "$(dirname "$0")" && pwd)
T=$(cd "$D/../.." && pwd)
for t in mkfs.ext4 mkfs.ext3 debugfs e2fsck; do
	command -v $t >/dev/null 2>&1 || { echo "ext4rw: SKIP (no $t)"; exit 0; }
done
case $(uname -m) in
	x86_64|amd64) A=x86_64 CRC="kernel/lib/crc32c.c arch/x86_64/crc32c.c" ;;
	aarch64|arm64) A=aarch64 CRC=kernel/lib/crc32c.c ;;
	*) echo "ext4rw: SKIP (no kernel headers for $(uname -m))"; exit 0 ;;
esac
O=$(mktemp -d)
[ "$1" = keep ] && EXT4RW_KEEP=1   # sh run.sh keep: for looking at a failing image
if [ -n "$EXT4RW_KEEP" ]; then echo "ext4rw: images kept in $O"; else trap 'rm -rf "$O"' EXIT; fi
CC=${CC:-cc}
# EXT4RW_ASAN=1: everything under AddressSanitizer (ASAN_OPTIONS=detect_leaks=0:
# the harness never frees what a mount allocated)
SAN=
[ "$1" = asan ] && EXT4RW_ASAN=1   # sh run.sh asan
if [ -n "$EXT4RW_ASAN" ]; then SAN="-fsanitize=address -fno-omit-frame-pointer"; ASAN_OPTIONS=detect_leaks=0; export ASAN_OPTIONS; fi

# the driver as the kernel builds it: its own headers, freestanding
sh "$T/scripts/genconfig.sh" "$T/defconfig" "$O/inc/generated/autoconf.h" "$O/auto.conf"
K="-std=gnu11 -ffreestanding -nostdinc -O1 -g -fno-strict-aliasing -w -I$T/include -I$T/drivers -I$T -I$T/arch/$A/include -I$O/inc"
for f in kernel/fs/ext2.c kernel/fs/ext4_csum.c kernel/fs/ext4_xattr.c kernel/lib/acl.c $CRC tests/ext4rw_host/kstubs.c tests/ext4rw_host/scenario.c tests/ext4rw_host/extents.c tests/ext4rw_host/xattrs.c; do
	$CC $K $SAN -c "$T/$f" -o "$O/$(echo "$f" | tr / _ | sed "s/[.]c$//").o"
done
$CC -std=gnu11 -O1 -g -Wall $SAN -c "$D/hostio.c" -o "$O/hostio.o"
$CC $SAN -Wl,--wrap=crc32c_update "$O"/*.o -o "$O/ext4rw"
$CC -std=gnu11 -O2 -Wall "$D/cutpower.c" -o "$O/cutpower"
$CC -std=gnu11 -O2 -Wall -DHOST_TEST -I"$T" -I"$T/include" "$T/tests/host_ext4csum.c" "$T/kernel/fs/ext4_csum.c" \
	"$T/kernel/lib/crc32c.c" -o "$O/ext4csum"
$CC -std=gnu11 -O2 -Wall -DHOST_TEST -I"$T" -I"$T/include" "$T/tests/host_jbd2csum.c" "$T/kernel/lib/crc32c.c" -o "$O/jbd2csum"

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

# EXT4RW_ONLY="PATTERN...": the filesystems so named, for several runs side by side
only() {
	[ -n "$EXT4RW_ONLY" ] || return 0
	set -f; for w in $EXT4RW_ONLY; do case $1 in $w) set +f; return 0 ;; esac; done
	set +f; return 1
}

fails=0
fsck_clean() {   # image what
	if ! e2fsck -fn "$1" > "$O/fsck.out" 2>&1; then
		echo "FAIL: $2: e2fsck -fn:"; sed 's/^/  /' "$O/fsck.out"; fails=$((fails + 1)); return 1
	fi
	# e2fsck -n names these and still exits 0
	if grep -q 'count wrong' "$O/fsck.out"; then
		echo "FAIL: $2: free counts:"; sed 's/^/  /' "$O/fsck.out"; fails=$((fails + 1)); return 1
	fi
}
variant() {   # name mode mkfs-command...
	only "$1" || return 0
	name=$1 mode=$2; shift 2
	img="$O/$name.img"
	if ! "$@" "$img" 64M >/dev/null 2>&1; then echo "[$name] skipped: $* not supported here"; return 0; fi
	debugfs -w -f "$O/populate" "$img" >/dev/null 2>&1
	e2fsck -fyD "$img" >/dev/null 2>&1 || [ $? -eq 1 ]
	fsck_clean "$img" "$name before" || return 0
	echo "[$name]"
	# ext3 has no extents: new files stay block-mapped and fallocate refuses
	if [ "$name" = ext3 ]; then export EXT4RW_NOEXT=1; else unset EXT4RW_NOEXT; fi
	if ! "$O/ext4rw" "$img" "$mode"; then fails=$((fails + 1)); return 0; fi
	unset EXT4RW_NOEXT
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
variant ext4-nolog    csum  mkfs.ext4 -q -F -b 4096 -O ^has_journal
variant ext4-nolog-1k csum  mkfs.ext4 -q -F -b 1024 -O ^has_journal
variant ext4-nocsum   plain mkfs.ext4 -q -F -b 1024 -O ^metadata_csum,^uninit_bg
variant ext3          plain mkfs.ext3 -q -F -b 1024
variant ext4-quota    ro    mkfs.ext4 -q -F -b 1024 -O quota
variant ext4-uninitbg ro    mkfs.ext4 -q -F -b 1024 -O ^metadata_csum,uninit_bg

# ---- jbd2 checksums (journal_checksum v2/v3): written, and replayed as Linux does

# images Linux 5.15 has mounted once (journal_checksum_v3, /d with 50 files, /big
# 8 MiB of text): kept xz-compressed in img/, unpacked per run; EXT4RW_IMGDIR
# points at other ones. Copied per variant, never touched.
if [ -n "$EXT4RW_IMGDIR" ]; then JV=$EXT4RW_IMGDIR
else
	JV=$O/linuximg; mkdir -p "$JV"
	for x in "$D"/img/*.img.xz; do
		[ -f "$x" ] && command -v xz >/dev/null 2>&1 && xz -dc "$x" > "$JV/$(basename "$x" .xz)"
	done
fi

jcheck() {   # img what [expect-bad]: every checksum in the log as fs/jbd2 computes it
	debugfs -R "dump <8> $O/journal.bin" "$1" >/dev/null 2>&1
	if out=$("$O/jbd2csum" "$O/journal.bin" $3); then echo "  $out"
	else echo "FAIL: $2: $out"; fails=$((fails + 1)); return 1; fi
}

jpost() {   # img name version: after the driver
	fsck_clean "$1" "$2 after the driver" || return 0
	if ! dumpe2fs -h "$1" 2>/dev/null | grep -q "journal_checksum_v$3"; then
		echo "FAIL: $2: journal_checksum_v$3 gone"; fails=$((fails + 1)); return 0
	fi
	echo "  e2fsck -fn: clean; dumpe2fs: journal_checksum_v$3 kept"
	if dumpe2fs -h "$1" 2>/dev/null | grep -q metadata_csum; then
		"$O/ext4csum" "$1" | tail -n 1 | grep -q "^ext4csum: OK" || { "$O/ext4csum" "$1"; fails=$((fails + 1)); return 0; }
		echo "  every checksum matches (host_ext4csum)"
	fi
	jcheck "$1" "$2" || return 0
}

drv() {   # img mode [expected exit status]: the driver, its output kept short
	if "$O/ext4rw" "$1" "$2" > "$O/drv.out" 2>&1; then st=0; else st=$?; fi
	if [ "$st" -ne "${3:-0}" ]; then
		echo "FAIL: driver $2 exited $st, wanted ${3:-0}:"; sed 's/^/  /' "$O/drv.out"
		fails=$((fails + 1)); return 1
	fi
}

linuxvar() {   # name file: an image Linux made and mounted
	only "$1" || return 0
	src="$JV/$2"; img="$O/$1.img"
	[ -f "$src" ] || { echo "[$1] skipped: no $src"; return 0; }
	cp "$src" "$img"
	echo "[$1]"
	fsck_clean "$img" "$1 before" || return 0
	jcheck "$img" "$1 before" || return 0
	drv "$img" linux || return 0
	jpost "$img" "$1" 3
}

# a 64M image with the log checksummed and one or two transactions pending, written
# by debugfs (libext2fs, which follows fs/jbd2): $1 name, $2 jbd2 csum version,
# $3 transactions, the rest mkfs.ext4's. N blocks from $B each, at B and B+100.
N=20
jtx_make() {
	name=$1 ver=$2 ntx=$3; shift 3
	img="$O/$name.img"
	mkfs.ext4 -q -F "$@" "$img" 64M >/dev/null 2>&1 || return 1
	debugfs -w -f "$O/populate" "$img" >/dev/null 2>&1
	e2fsck -fyD "$img" >/dev/null 2>&1 || [ $? -eq 1 ]
	BS=$(dumpe2fs -h "$img" 2>/dev/null | awk '/^Block size:/ { print $3 }')
	B=$(debugfs -R "ffb $N 9000" "$img" 2>/dev/null | sed 's/.*: //' | awk '{ print $1 }')
	head -c $((N * BS)) /dev/urandom > "$O/tx1.bin"
	head -c $((N * BS)) /dev/urandom > "$O/tx2.bin"
	B2=$((B + 100))
	dd if="$img" of="$O/orig1.bin" bs=$BS skip=$B count=$N 2>/dev/null
	dd if="$img" of="$O/orig2.bin" bs=$BS skip=$B2 count=$N 2>/dev/null
	{
		echo "jo -c -v $ver"; echo "jw -b $B-$((B + N - 1)) $O/tx1.bin"; echo "jc"
		if [ "$ntx" -gt 1 ]; then echo "jo"; echo "jw -b $B2-$((B2 + N - 1)) $O/tx2.bin"; echo "jc"; fi
	} > "$O/jcmds"
	debugfs -w -f "$O/jcmds" "$img" >/dev/null 2>&1
	dumpe2fs -h "$img" 2>/dev/null | grep -q needs_recovery || { echo "[$name] no pending log made"; return 1; }
	dumpe2fs -h "$img" 2>/dev/null | grep -q "journal_checksum_v$ver" || { echo "[$name] log not checksummed"; return 1; }
}

region() {   # img start which: the N blocks at start equal this file?
	dd if="$1" bs=$BS skip=$2 count=$N 2>/dev/null | cmp -s - "$3"
}

# the pending log is replayed at mount, then the namespace scenario runs on top
jtx_variant() {   # name version mkfs-args
	only "$1" || return 0
	name=$1 ver=$2; shift 2
	jtx_make "$name" "$ver" 2 "$@" || { echo "[$name] skipped"; return 0; }
	echo "[$name]"
	cp "$O/$name.img" "$O/$name.full.img"
	jcheck "$O/$name.img" "$name as debugfs left it" || return 0
	drv "$O/$name.img" mountonly || return 0
	region "$O/$name.img" $B "$O/tx1.bin" && region "$O/$name.img" $B2 "$O/tx2.bin" ||
		{ echo "FAIL: $name: the two pending transactions were not replayed"; fails=$((fails + 1)); return 0; }
	echo "  both pending transactions replayed (blocks equal)"
	jpost "$O/$name.img" "$name" "$ver"
	echo "[$name + scenario]"
	drv "$O/$name.full.img" csum || return 0
	jpost "$O/$name.full.img" "$name + scenario" "$ver"
}

# the commit checksum of the second transaction is wrong: it and nothing after it is
# replayed; the first is
jbad_commit() {   # name version mkfs-args
	only "$1" || return 0
	name=$1 ver=$2; shift 2
	jtx_make "$name" "$ver" 2 "$@" || { echo "[$name] skipped"; return 0; }
	echo "[$name]"
	img="$O/$name.img"
	cb=$(debugfs -R logdump "$img" 2>/dev/null | awk '/sequence 2, type 2/ { print $NF }')
	phys=$(debugfs -R "bmap <8> $cb" "$img" 2>/dev/null)
	printf '\336\255\276\357' | dd of="$img" bs=1 seek=$((phys * BS + 16)) conv=notrunc 2>/dev/null
	jcheck "$img" "$name with the damaged commit" expect-bad || return 0
	cp "$img" "$O/$name.linux.img"
	drv "$img" mountonly || return 0
	region "$img" $B "$O/tx1.bin" || { echo "FAIL: $name: transaction 1 not replayed"; fails=$((fails + 1)); return 0; }
	region "$img" $B2 "$O/orig2.bin" || { echo "FAIL: $name: the damaged transaction was replayed"; fails=$((fails + 1)); return 0; }
	echo "  transaction 1 replayed, the one with the bad commit checksum not"
	# what e2fsck (the reference) makes of the same log
	e2fsck -fy "$O/$name.linux.img" > "$O/fsck.out" 2>&1 || true
	region "$O/$name.linux.img" $B "$O/tx1.bin" && region "$O/$name.linux.img" $B2 "$O/orig2.bin" ||
		{ echo "FAIL: $name: e2fsck replays differently"; fails=$((fails + 1)); return 0; }
	echo "  e2fsck -fy on the same log replays the same way"
	jpost "$img" "$name" "$ver"
}

# one data block's copy in the log is damaged: Linux skips that block, replays the
# rest and fails the recovery (the log stays for e2fsck)
jbad_tag() {   # name version mkfs-args
	only "$1" || return 0
	name=$1 ver=$2; shift 2
	jtx_make "$name" "$ver" 1 "$@" || { echo "[$name] skipped"; return 0; }
	echo "[$name]"
	img="$O/$name.img"
	phys=$(debugfs -R "bmap <8> 5" "$img" 2>/dev/null)   # the 4th data block: descriptor 1, data 2..21
	printf '\336\255\276\357' | dd of="$img" bs=1 seek=$((phys * BS + 100)) conv=notrunc 2>/dev/null
	cp "$img" "$O/$name.linux.img"
	drv "$img" badlog || return 0
	dumpe2fs -h "$img" 2>/dev/null | grep -q needs_recovery || { echo "FAIL: $name: the log was cleared"; fails=$((fails + 1)); return 0; }
	dumpe2fs -h "$img" 2>/dev/null | awk '/^Journal start:/ { exit $3 == 0 }' ||
		{ echo "FAIL: $name: the log start was cleared"; fails=$((fails + 1)); return 0; }
	bad=$(nwrong "$img")
	if [ "$bad" -ne 1 ]; then echo "FAIL: $name: $bad blocks differ from the transaction, wanted exactly 1"; fails=$((fails + 1)); return 0; fi
	echo "  mounted read-only, the log kept; 19 of 20 blocks replayed, the damaged one skipped"
	# the reference: e2fsck's replay of the same log (a port of fs/jbd2/recovery.c)
	e2fsck -fy "$O/$name.linux.img" > "$O/fsck.out" 2>&1 || true
	bad=$(nwrong "$O/$name.linux.img")
	if [ "$bad" -ne 1 ]; then echo "FAIL: $name: e2fsck replayed all but $bad blocks, Ranix all but 1"; fails=$((fails + 1)); return 0; fi
	echo "  e2fsck -fy on a copy: the same 19 blocks replayed, the damaged one skipped"
}

# a block that cannot be written to its place: the log is its only copy, so the log
# stays, and the disk is not written past it
jbad_home() {   # name version mkfs-args
	only "$1" || return 0
	name=$1 ver=$2; shift 2
	jtx_make "$name" "$ver" 1 "$@" || { echo "[$name] skipped"; return 0; }
	echo "[$name]"
	img="$O/$name.img"
	EXT4RW_BADAT=$(((B + 3) * BS)) drv "$img" badlog || true
	dumpe2fs -h "$img" 2>/dev/null | grep -q needs_recovery || { echo "FAIL: $name: the log was given up, block $((B + 3)) is lost"; fails=$((fails + 1)); return 0; }
	e2fsck -fy "$img" > "$O/fsck.out" 2>&1 || true
	region "$img" $B "$O/tx1.bin" || { echo "FAIL: $name: e2fsck cannot replay what was kept"; fails=$((fails + 1)); return 0; }
	echo "  a failed write home: read-only, the log kept, replayed by e2fsck later"
}

# what Linux leaves when blocks of a logged transaction are freed and used again:
# transaction 2 revokes the first half of what 1 wrote, 3 writes the first quarter
# anew. The second quarter must stay as it is on the disk, as e2fsck leaves it.
jrevoke() {   # name version mkfs-args
	only "$1" || return 0
	name=$1 ver=$2; shift 2
	jtx_make "$name" "$ver" 1 "$@" || { echo "[$name] skipped"; return 0; }
	echo "[$name]"
	img="$O/$name.img"
	{
		echo "jo -c -v $ver"; echo "jw -r $B-$((B + 9)) -b $B2-$((B2 + N - 1)) $O/tx2.bin"; echo "jc"
		echo "jo"; echo "jw -b $B-$((B + 4)) $O/tx2.bin"; echo "jc"
	} > "$O/jcmds"
	debugfs -w -f "$O/jcmds" "$img" > "$O/jcmds.out" 2>&1
	debugfs -R logdump "$img" 2>/dev/null | grep -q "type 5" || { echo "FAIL: $name: no revoke block in the log"; cat "$O/jcmds.out"; fails=$((fails + 1)); return 0; }
	cp "$img" "$O/$name.linux.img"
	e2fsck -fy "$O/$name.linux.img" > "$O/fsck.out" 2>&1 || true
	{
		dd if="$O/tx2.bin" bs=$BS count=5; dd if="$O/orig1.bin" bs=$BS skip=5 count=5
		dd if="$O/tx1.bin" bs=$BS skip=10
	} > "$O/rev.bin" 2>/dev/null
	region "$O/$name.linux.img" $B "$O/rev.bin" || { echo "FAIL: $name: e2fsck left something else than the test expects"; fails=$((fails + 1)); return 0; }
	drv "$img" mountonly || return 0
	region "$img" $B "$O/rev.bin" && region "$img" $B2 "$O/tx2.bin" ||
		{ echo "FAIL: $name: replayed otherwise than by e2fsck"; fails=$((fails + 1)); return 0; }
	echo "  replayed as by e2fsck: 5 blocks revoked stay, 5 written again after it"
	jpost "$img" "$name" "$ver"
}

# a list of orphans as Linux leaves one: a file with a name, in the middle of a
# truncate (blocks past its size), and one unlinked while it was open
orphans() {   # name mkfs-args
	only "$1" || return 0
	name=$1; shift
	img="$O/$name.img"
	"$@" "$img" 64M >/dev/null 2>&1 || { echo "[$name] skipped"; return 0; }
	debugfs -w -f "$O/populate" "$img" >/dev/null 2>&1
	debugfs -w -R "write $O/data open" "$img" >/dev/null 2>&1
	cut=$(debugfs -R "stat /linux/file" "$img" 2>/dev/null | sed -n 's/^Inode: \([0-9]*\).*/\1/p')
	open=$(debugfs -R "stat /open" "$img" 2>/dev/null | sed -n 's/^Inode: \([0-9]*\).*/\1/p')
	{
		echo "sif /linux/file size 5000"; echo "sif /linux/file dtime $open"
		echo "sif <$open> links_count 0"; echo "unlink /open"; echo "ssv last_orphan $cut"; echo "ssv state 0"
	} > "$O/ocmds"
	debugfs -w -f "$O/ocmds" "$img" > "$O/ocmds.out" 2>&1
	echo "[$name]"
	drv "$img" mountonly || return 0
	fsck_clean "$img" "$name after the driver" || return 0
	head -c 5000 "$O/data" > "$O/want.bin"; rm -f "$O/got.bin"
	debugfs -R "dump /linux/file $O/got.bin" "$img" >/dev/null 2>&1
	cmp -s "$O/want.bin" "$O/got.bin" || { echo "FAIL: $name: the file that was being truncated is not its first 5000 bytes"; fails=$((fails + 1)); return 0; }
	[ "$(debugfs -R "stat /linux/file" "$img" 2>/dev/null | sed -n 's/.*Links: \([0-9]*\).*/\1/p')" = 1 ] || { echo "FAIL: $name: links"; fails=$((fails + 1)); return 0; }
	echo "  a file cut by a truncate keeps its name and size, an unlinked one is gone; e2fsck -fn: clean"
}

# without a log only e2fsck may call an uncleanly unmounted filesystem clean, and
# only it takes the mark of an error away
staysdirty() {   # name state expected mkfs-args
	only "$1" || return 0
	name=$1 state=$2 want=$3; shift 3
	img="$O/$name.img"
	"$@" "$img" 64M >/dev/null 2>&1 || { echo "[$name] skipped"; return 0; }
	debugfs -w -R "ssv state $state" "$img" >/dev/null 2>&1
	echo "[$name]"
	drv "$img" mountonly || return 0
	got=$(dumpe2fs -h "$img" 2>/dev/null | sed -n 's/^Filesystem state: *//p')
	[ "$got" = "$want" ] || { echo "FAIL: $name: state '$got' after the driver, wanted '$want'"; fails=$((fails + 1)); return 0; }
	echo "  mounted, written, unmounted: still '$got'"
}

# an encrypted file on the list: its last block is cipher text to the block's end, and
# without the key nothing in it may be zeroed
orphan_crypt() {   # name mkfs-args
	only "$1" || return 0
	name=$1; shift
	img="$O/$name.img"
	"$@" "$img" 64M >/dev/null 2>&1 || { echo "[$name] skipped"; return 0; }
	head -c 8192 /dev/urandom > "$O/crypt"; tail -c 4096 "$O/crypt" > "$O/crypt2"
	printf 'write %s f\nsif f size 5000\nsif f flags 0x80800\n' "$O/crypt" | debugfs -w -f - "$img" >/dev/null 2>&1
	ino=$(debugfs -R "stat f" "$img" 2>/dev/null | sed -n 's/^Inode: \([0-9]*\).*/\1/p')
	debugfs -w -R "ssv last_orphan $ino" "$img" >/dev/null 2>&1
	at=$(debugfs -R "bmap f 1" "$img" 2>/dev/null)
	echo "[$name]"
	drv "$img" mountonly || return 0
	dd if="$img" bs=4096 skip=$at count=1 2>/dev/null | cmp -s - "$O/crypt2" ||
		{ echo "FAIL: $name: the last block of an encrypted file was changed"; fails=$((fails + 1)); return 0; }
	echo "  its cipher text is as it was"
}

# numbers a damaged list may hold: an inode that is free already, a ring of two
orphan_bad() {   # name free|ring mkfs-args
	only "$1" || return 0
	name=$1 how=$2; shift 2
	img="$O/$name.img"
	"$@" "$img" 64M >/dev/null 2>&1 || { echo "[$name] skipped"; return 0; }
	i=$(debugfs -R "ffi" "$img" 2>/dev/null | sed -n 's/.*: *\([0-9]*\)$/\1/p')   # the next two files'
	if [ $how = free ]; then echo "ssv last_orphan 100"
	else printf 'write %s a\nwrite %s b\nsif a links_count 0\nsif b links_count 0\nsif a dtime %s\nsif b dtime %s\nunlink a\nunlink b\nssv last_orphan %s\n' "$O/data" "$O/data" $((i + 1)) $i $i
	fi | debugfs -w -f - "$img" >/dev/null 2>&1
	echo "[$name]"
	drv "$img" mountonly || return 0
	drv "$img" mountonly || return 0   # the mark outlives a second mount
	dumpe2fs -h "$img" 2>/dev/null | grep -q '^Filesystem state:.*with errors' ||
		{ echo "FAIL: $name: the broken list is not noted on the disk"; fails=$((fails + 1)); return 0; }
	debugfs -w -R "ssv state 1" "$img" >/dev/null 2>&1   # the mark alone makes e2fsck complain
	fsck_clean "$img" "$name after the driver" || return 0
	echo "  nothing released twice; e2fsck -fn: clean"
}

# mount -o ro of a clean disk writes nothing; made writable after it, the log is used
askro() {   # name mkfs-args
	only "$1" || return 0
	name=$1; shift
	img="$O/$name.img"
	"$@" "$img" 64M >/dev/null 2>&1 || { echo "[$name] skipped"; return 0; }
	echo "[$name]"
	cp "$img" "$img.fixed"; drv "$img.fixed" askro-fixed || return 0; rm -f "$img.fixed"
	drv "$img" askro || return 0
	fsck_clean "$img" "$name after the driver" && echo "  read-only without a write, then writable; e2fsck -fn: clean"
}

nwrong() {   # img: of the N blocks tx1 wrote at B, how many differ
	w=0; i=0
	while [ $i -lt $N ]; do
		dd if="$1" bs=$BS skip=$((B + i)) count=1 2>/dev/null > "$O/got.blk"
		dd if="$O/tx1.bin" bs=$BS skip=$i count=1 2>/dev/null > "$O/want.blk"
		cmp -s "$O/got.blk" "$O/want.blk" || w=$((w + 1))
		i=$((i + 1))
	done
	echo $w
}

# a crash in the middle of the n-th commit (committed, half written home) on a
# checksummed log: the log Ranix wrote is checked, replayed by e2fsck (Linux's
# jbd2 code) and by Ranix's own mount
jcrash() {   # name n source-image-or-mkfs-args...
	only "$1" || return 0
	name=$1 n=$2; shift 2
	img="$O/$name.img"
	if [ "$1" = "-" ]; then
		[ -f "$JV/$2" ] || { echo "[$name] skipped: no $JV/$2"; return 0; }
		cp "$JV/$2" "$img"; mode=linux
	else
		mkfs.ext4 -q -F "$@" "$img" 64M >/dev/null 2>&1 || { echo "[$name] skipped"; return 0; }
		debugfs -w -f "$O/populate" "$img" >/dev/null 2>&1
		e2fsck -fyD "$img" >/dev/null 2>&1 || [ $? -eq 1 ]
		# debugfs only checksums a log it writes a transaction to; one block
		# of free space, replayed by a first mount, leaves the log checksummed and empty
		fb=$(debugfs -R "ffb 1 9000" "$img" 2>/dev/null | sed 's/.*: //' | awk '{ print $1 }')
		head -c 4096 /dev/urandom > "$O/one.bin"
		printf 'jo -c\njw -b %s %s\njc\n' "$fb" "$O/one.bin" > "$O/jcmds"
		debugfs -w -f "$O/jcmds" "$img" >/dev/null 2>&1
		drv "$img" mountonly || return 0
		mode=csum
	fi
	echo "[$name]"
	if [ -n "$XCRASH" ]; then   # extent stages first, the crash in the last (estage is below)
		MD="$O/models-$name"; rm -rf "$MD"; mkdir -p "$MD"; export EXT4RW_MODELDIR="$MD"
		estage "$img" "$name" $XSTAGES || return 0
		mode=ext:$XCRASH
	fi
	ver=$(dumpe2fs -h "$img" 2>/dev/null | sed -n 's/.*journal_checksum_v\([23]\).*/\1/p')
	[ -n "$ver" ] || { echo "[$name] skipped: no checksummed log"; return 0; }
	EXT4RW_CRASH=$n drv "$img" $mode 2 || return 0
	dumpe2fs -h "$img" 2>/dev/null | grep -q needs_recovery || { echo "FAIL: $name: no pending log after the crash"; fails=$((fails + 1)); return 0; }
	echo "  crashed at commit $n: log pending ($(dumpe2fs -h "$img" 2>/dev/null | awk '/^Journal start:/ { printf "start %s", $3 }'))"
	jcheck "$img" "$name pending log" || return 0
	cp "$img" "$O/$name.linux.img"
	e2fsck -fy "$O/$name.linux.img" > "$O/fsck.out" 2>&1 || [ $? -le 1 ] ||
		{ echo "FAIL: $name: e2fsck on the crashed image:"; sed 's/^/  /' "$O/fsck.out"; fails=$((fails + 1)); return 0; }
	grep -qi "journal.*checksum\|corrupt\|abort" "$O/fsck.out" &&
		{ echo "FAIL: $name: e2fsck complains about the log:"; sed 's/^/  /' "$O/fsck.out"; fails=$((fails + 1)); return 0; }
	grep -q "recovering journal" "$O/fsck.out" || { echo "FAIL: $name: e2fsck did not replay"; fails=$((fails + 1)); return 0; }
	fsck_clean "$O/$name.linux.img" "$name replayed by e2fsck" || return 0
	echo "  e2fsck -fy replayed it (no checksum complaint), result clean"
	drv "$img" mountonly || return 0
	jpost "$img" "$name replayed by Ranix" "$ver"
}

linuxvar linux-1k  linux-ext4-1024.img
linuxvar linux-4k  linux-ext4-4096.img
jtx_variant jtx-v3-1k  3 -b 1024
jtx_variant jtx-v3-4k  3 -b 4096
jtx_variant jtx-v2-1k-32bit 2 -b 1024 -O ^64bit
jtx_variant jtx-v2-4k  2 -b 4096
jrevoke jrevoke-v3-1k 3 -b 1024
jrevoke jrevoke-v3-4k 3 -b 4096
jrevoke jrevoke-v2-1k-32bit 2 -b 1024 -O ^64bit
orphans orphans-4k mkfs.ext4 -q -F -b 4096
orphans orphans-1k mkfs.ext4 -q -F -b 1024
orphans orphans-ext3 mkfs.ext3 -q -F -b 1024
staysdirty unclean-nolog 0 'not clean' mkfs.ext4 -q -F -b 4096 -O ^has_journal
staysdirty error-noted 3 'clean with errors' mkfs.ext4 -q -F -b 4096
orphan_crypt orphan-crypt mkfs.ext4 -q -F -b 4096 -O encrypt
orphan_bad orphan-free free mkfs.ext4 -q -F -b 4096
orphan_bad orphan-ring ring mkfs.ext4 -q -F -b 4096
askro askro-4k mkfs.ext4 -q -F -b 4096
askro askro-nolog mkfs.ext4 -q -F -b 1024 -O ^has_journal
jbad_commit jbadcommit-v3-1k 3 -b 1024
jbad_commit jbadcommit-v2-4k 2 -b 4096
jbad_tag    jbadtag-v3-1k    3 -b 1024
jbad_tag    jbadtag-v2-4k    2 -b 4096
jbad_home   jbadhome-v3-4k   3 -b 4096
jcrash crash-linux-1k 3 - linux-ext4-1024.img
jcrash crash-linux-4k 5 - linux-ext4-4096.img
jcrash crash-mkfs-1k  4 -b 1024
jcrash crash-mkfs-4k  6 -b 4096

# ---- extent files (extents.c): stages run in turn on one image. After each:
# e2fsck -fn clean, every checksum matching, and every file the harness holds a
# model of equal, byte for byte, to what debugfs (libext2fs, Linux's reading of
# the extents) dumps from the image. The driver compares the models itself too,
# warm and after a remount.

edepth() {   # img path: levels of the extent tree below the inode, by debugfs
	debugfs -R "ex $2" "$1" 2>/dev/null | awk '$1 ~ /^[0-9]+\/$/ { split($1, a, "/"); if (a[1] + 0 > m) m = a[1] + 0 } END { print m + 0 }'
}

estage() {   # img name stage...
	img=$1 name=$2; shift 2
	for st in "$@"; do
		if ! "$O/ext4rw" "$img" "ext:$st" > "$O/drv.out" 2>&1; then
			echo "FAIL: [$name] stage $st:"; sed 's/^/  /' "$O/drv.out" | head -20; fails=$((fails + 1)); return 1
		fi
		fsck_clean "$img" "$name after $st" || return 1
		if dumpe2fs -h "$img" 2>/dev/null | grep -q metadata_csum; then
			"$O/ext4csum" "$img" | tail -n 1 | grep -q "^ext4csum: OK" || { "$O/ext4csum" "$img" | tail -n 5; echo "FAIL: [$name] $st: checksums"; fails=$((fails + 1)); return 1; }
		fi
		if dumpe2fs -h "$img" 2>/dev/null | grep -q "journal_checksum_v"; then
			jcheck "$img" "$name $st" > "$O/jc.out" || { cat "$O/jc.out"; return 1; }   # host_jbd2csum
		fi
		nm=0
		for m in "$MD"/*; do
			[ -f "$m" ] || continue
			p=$(basename "$m" | tr % /)
			rm -f "$O/dump.bin"
			debugfs -R "dump /$p $O/dump.bin" "$img" >/dev/null 2>&1
			cmp -s "$m" "$O/dump.bin" || { echo "FAIL: [$name] $st: /$p differs from the model (debugfs dump)"; fails=$((fails + 1)); return 1; }
			nm=$((nm + 1))
		done
		echo "  $st: e2fsck clean, checksums match, $nm files equal their model in debugfs"
	done
}

want_depth() {   # img name path min [max]
	d=$(edepth "$1" "$3")
	if [ "$d" -lt "$4" ] || [ "$d" -gt "${5:-9}" ]; then echo "FAIL: [$2] extent depth of $3 is $d, wanted $4..${5:-9}"; fails=$((fails + 1)); return 1; fi
	echo "  extent tree of $3: depth $d"
}

estages() {   # name mkfs-args size: the stages, with the depth the tree must have between them
	only "$1" || return 0
	name=$1 size=$2; shift 2
	img="$O/x-$name.img"
	"$@" "$img" "$size" >/dev/null 2>&1 || { echo "[$name] skipped: $* not supported here"; return 0; }
	MD="$O/models-$name"; rm -rf "$MD"; mkdir -p "$MD"; export EXT4RW_MODELDIR="$MD"
	BSZ=$(dumpe2fs -h "$img" 2>/dev/null | awk '/^Block size:/ { print $3 }')
	echo "[$name]"
	case $name in ext3*) export EXT4RW_NOEXT=1 ;; *) unset EXT4RW_NOEXT ;; esac
	estage "$img" "$name" new sums || return 0
	if [ -z "$EXT4RW_NOEXT" ]; then
		fl=extent
		debugfs -R "stat /e_5k" "$img" 2>/dev/null | grep -q "Flags: 0x80000" || fl=none
		[ $fl = extent ] && echo "  a new file has EXTENTS_FL" || { echo "FAIL: [$name] a new file has no EXTENTS_FL"; fails=$((fails + 1)); }
	else
		debugfs -R "stat /e_5k" "$img" 2>/dev/null | grep -q "Flags: 0x0" && echo "  a new file on ext3 stays block-mapped" ||
			{ echo "FAIL: [$name] ext3 file got flags"; fails=$((fails + 1)); }
	fi
	estage "$img" "$name" interleave || return 0
	if [ -z "$EXT4RW_NOEXT" ]; then
		if [ "$BSZ" = 1024 ]; then want_depth "$img" "$name" /e_ia 2 || return 0; else want_depth "$img" "$name" /e_ia 1 || return 0; fi
	fi
	estage "$img" "$name" random overwrite fault trunc1 trunc2 trunc3 || return 0
	estage "$img" "$name" trunc4 || return 0
	[ -z "$EXT4RW_NOEXT" ] && { want_depth "$img" "$name" /e_ia 0 0 || return 0; }
	estage "$img" "$name" trunc5 falloc falloc_write falloc_punch || return 0
	unset EXT4RW_MODELDIR EXT4RW_NOEXT
}

# a nearly full disk: fallocate that cannot finish gives everything back; writes
# stop short without losing what was written; unwritten blocks that need a tree
# block to be split off fail cleanly
efull() {   # name mkfs-args
	only "$1" || return 0
	name=$1; shift
	img="$O/x-$name.img"
	"$@" "$img" 8M >/dev/null 2>&1 || { echo "[$name] skipped"; return 0; }
	MD="$O/models-$name"; rm -rf "$MD"; mkdir -p "$MD"; export EXT4RW_MODELDIR="$MD"
	echo "[$name]"
	estage "$img" "$name" fill falloc_full write_full
	unset EXT4RW_MODELDIR
}

# files Linux made: adopted into the model, then written over, grown, cut
elinux() {   # name image
	only "$1" || return 0
	src="$JV/$2"; img="$O/x-$1.img"
	[ -f "$src" ] || { echo "[$1] skipped: no $src"; return 0; }
	cp "$src" "$img"
	MD="$O/models-$1"; rm -rf "$MD"; mkdir -p "$MD"; export EXT4RW_MODELDIR="$MD"
	echo "[$1]"
	estage "$img" "$1" adopt linuxw1 linuxw2 linuxw3
	unset EXT4RW_MODELDIR
}

estages ext4x-1k       64M mkfs.ext4 -q -F -b 1024
estages ext4x-4k       64M mkfs.ext4 -q -F -b 4096
estages ext4x-seed-1k  64M mkfs.ext4 -q -F -b 1024 -O metadata_csum_seed
estages ext4x-nolog    64M mkfs.ext4 -q -F -b 4096 -O ^has_journal
estages ext4x-nocsum   64M mkfs.ext4 -q -F -b 1024 -O ^metadata_csum,^uninit_bg
estages ext3x-1k       64M mkfs.ext3 -q -F -b 1024
# a full disk, and a file that another thread cuts in the middle of a write to it
ecutfile() {   # name mkfs-args
	name=$1; shift
	img="$O/x-$name.img"
	"$@" "$img" 8M >/dev/null 2>&1 || { echo "[$name] skipped"; return 0; }
	MD="$O/models-$name"; rm -rf "$MD"; mkdir -p "$MD"; export EXT4RW_MODELDIR="$MD"
	echo "[$name]"
	estage "$img" "$name" cut || true
	unset EXT4RW_MODELDIR
}

efull ext4-full-1k mkfs.ext4 -q -F -b 1024
efull ext4-full-4k mkfs.ext4 -q -F -b 4096
ecutfile ext4-cut-1k mkfs.ext4 -q -F -b 1024
ecutfile ext4-cut-4k mkfs.ext4 -q -F -b 4096
ecutfile ext3-cut-1k mkfs.ext3 -q -F -b 1024
# a crash in the middle of extent writes, truncates and fallocates: the log that is
# left must replay to a clean filesystem (e2fsck -fy, then Ranix's own mount)
XSTAGES="new interleave"; XCRASH=random
jcrash crash-ext-1k 2 -b 1024
jcrash crash-ext-4k 3 -b 4096
XSTAGES="new interleave random trunc1"; XCRASH=trunc2
jcrash crash-trunc-1k 2 -b 1024
XSTAGES="new interleave random trunc1 trunc2"; XCRASH=trunc3
jcrash crash-trunc3-1k 1 -b 1024
XSTAGES="new interleave random trunc1"; XCRASH=falloc
jcrash crash-falloc-1k 2 -b 1024
XSTAGES="new interleave falloc"; XCRASH=falloc_write
jcrash crash-falloc-write-1k 1 -b 1024
XCRASH=; unset EXT4RW_MODELDIR
elinux linux-x-1k linux-ext4-1024.img
elinux linux-x-4k linux-ext4-4096.img

# ---- power cuts: a run's writes, flushes and promises go to a log, and the disk is
# put together as it may be after any number of them: what was flushed is there, of
# what was written since each piece or not (cutpower.c). With the filesystem's log
# replayed, once by e2fsck and nothing else, once by Ranix's own mount, e2fsck -fn must
# find nothing to repair, every checksum must match, and what an fsync that had
# returned promised must be in the files.
CUTS=${EXT4RW_CUTS:-10}   # more of them for a longer look
cut_check() {   # img what promises...
	ci=$1 cw=$2; shift 2
	fsck_clean "$ci" "$cw" || return 1
	if dumpe2fs -h "$ci" 2>/dev/null | grep -q metadata_csum; then
		"$O/ext4csum" "$ci" > "$O/cs.out" 2>&1 || true
		tail -n 1 "$O/cs.out" | grep -q "^ext4csum: OK" || { echo "FAIL: $cw: checksums:"; tail -n 5 "$O/cs.out"; fails=$((fails + 1)); return 1; }
	fi
	[ "$stage" != csum ] || return 0
	rm -rf "$O/files"; mkdir "$O/files"
	debugfs -R "rdump / $O/files" "$ci" >/dev/null 2>&1
	"$O/cutpower" check "$O/files" "$@" || { echo "FAIL: $cw: an fsync's promise is broken"; fails=$((fails + 1)); return 1; }
}
ecut() {   # name mode[@of how many of the last writes and flushes, else all] size mkfs-command...
	only "$1" || return 0
	name=$1 stage=${2%@*} last=${2#*@} size=$3; shift 3
	img="$O/c-$name.img"
	"$@" "$img" "$size" >/dev/null 2>&1 || { echo "[$name] skipped: $* not supported here"; return 0; }
	[ "$stage" = csum ] && debugfs -w -f "$O/populate" "$img" >/dev/null 2>&1
	cp "$img" "$O/before.img"
	echo "[$name]"
	unset EXT4RW_MODELDIR
	EXT4RW_LOG="$O/writes.log" "$O/ext4rw" "$img" "$stage" > "$O/drv.out" 2>&1 || { echo "FAIL: [$name] $stage:"; sed 's/^/  /' "$O/drv.out"; fails=$((fails + 1)); return 0; }
	n=$("$O/cutpower" "$O/writes.log") k=0 replayed=0
	{ [ "$last" != "$stage" ] && [ "$last" -lt "$n" ]; } || last=$n
	while [ $k -le $CUTS ]; do
		c=$((n - last + last * k / CUTS))
		cp "$O/before.img" "$img"
		p=$("$O/cutpower" "$O/writes.log" "$img" $c $k)
		cp "$img" "$O/own.img"
		dumpe2fs -h "$img" 2>/dev/null | grep -q needs_recovery && replayed=$((replayed + 1))
		e2fsck -E journal_only -y "$img" >/dev/null 2>&1 || true
		cut_check "$img" "[$name] cut after $c of $n, replayed by e2fsck" $p || return 0
		"$O/ext4rw" "$O/own.img" mountonly > "$O/drv.out" 2>&1 || { echo "FAIL: [$name] cut after $c of $n: Ranix's mount:"; sed 's/^/  /' "$O/drv.out"; fails=$((fails + 1)); return 0; }
		cut_check "$O/own.img" "[$name] cut after $c of $n, replayed by Ranix" $p || return 0
		k=$((k + 1))
	done
	echo "  $((CUTS + 1)) power cuts in the last $last of $n writes and flushes ($replayed left a log to replay): clean, checksums match, promises kept"
}
ecut cut-promise-1k ext:promise 16M mkfs.ext4 -q -F -b 1024
ecut cut-promise-4k ext:promise 32M mkfs.ext4 -q -F -b 4096
ecut cut-logend-1k  ext:logend  16M mkfs.ext4 -q -F -b 1024
ecut cut-logend-4k  ext:logend  32M mkfs.ext4 -q -F -b 4096
ecut cut-removed-1k ext:removed 16M mkfs.ext4 -q -F -b 1024
ecut cut-removed-4k ext:removed 32M mkfs.ext4 -q -F -b 4096
ecut cut-reuse-1k   ext:reuse   32M mkfs.ext4 -q -F -b 1024
ecut cut-full1-1k   ext:full1   16M mkfs.ext4 -q -F -b 1024
ecut cut-full1-ext3 ext:full1   16M mkfs.ext3 -q -F -b 1024
ecut cut-full2-1k   ext:full2@40 16M mkfs.ext4 -q -F -b 1024
ecut cut-full3-1k   ext:full3@120 16M mkfs.ext4 -q -F -b 1024
ecut cut-full3-ext3 ext:full3@120 16M mkfs.ext3 -q -F -b 1024
ecut cut-grow-1k    ext:grow    16M mkfs.ext4 -q -F -b 1024
ecut cut-grow-4k    ext:grow    32M mkfs.ext4 -q -F -b 4096
ecut cut-names-1k   csum        64M mkfs.ext4 -q -F -b 1024
ecut cut-names-4k   csum        64M mkfs.ext4 -q -F -b 4096

if [ $fails -ne 0 ]; then echo "ext4rw: $fails FAILED"; exit 1; fi
echo "ext4rw: OK"
