#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# kernel/fs/{gpt,mbr}.c against Linux: numbers, places, sizes and PARTUUIDs of
# partitions on disks laid out as installers and people lay them out. Linux's
# word is the running kernel's (a loop device; needs root or sudo -n) and, for
# the PARTUUID, util-linux's; without root only util-linux's.
# Usage: bash tests/parttab_host/run.sh
set -u
cd "$(dirname "$0")/../.."
export PATH=$PATH:/sbin:/usr/sbin LC_ALL=C
B=$(mktemp -d "${TMPDIR:-/tmp}/parttab.XXXXXX"); trap 'rm -rf "$B"' EXIT
PASS=0; FAIL=0
for t in sfdisk partx; do command -v $t > /dev/null || { echo "[parttab] SKIP: no $t"; exit 0; }; done
cc -std=gnu11 -O2 -w -fsanitize=address,undefined -Itests/ntfs/shim tests/parttab_host/parttab.c kernel/fs/gpt.c kernel/fs/mbr.c -o "$B/parttab" || exit 1
S=; [ "$(id -u)" = 0 ] || S="sudo -n"
$S true 2> /dev/null && $S losetup -f > /dev/null 2>&1 && KERNEL=1 || { KERNEL=0; echo "[parttab] no root: held against util-linux only"; }

# what the running Linux registers for IMG with SS-byte sectors: "number start size".
# udevd reads a new disk as well and may have Linux scan it once more, which takes
# the partitions away for a moment: the scan and the reading are done under the
# device's lock, which udevd respects (systemd's BLOCK_DEVICE_LOCKING)
linux_says() {
	local l; l=$($S losetup -b "$2" -Pf --show "$1") || return 1
	$S flock "$l" sh -c 'n=0; until blockdev --rereadpt "$1" 2> /dev/null; do n=$((n + 1)); [ $n -lt 100 ] || exit 1; sleep 0.05; done
		for p in /sys/class/block/"${1#/dev/}"p*; do
			[ ! -e "$p/partition" ] || echo "$(cat "$p/partition") $(cat "$p/start") $(cat "$p/size")"
		done' - "$l" | sort -n
	$S losetup -d "$l"
}

# case NAME SECTORSIZE < sfdisk script
try() {
	local n=$1 ss=$2 img="$B/d.img"
	rm -f "$img"; truncate -s 256M "$img"
	if [ "$ss" = 512 ]; then sfdisk -q --no-tell-kernel "$img" > "$B/sf" 2>&1
	else
		[ $KERNEL = 1 ] || { echo "[parttab] SKIP $n: needs root"; return; }
		local l; l=$($S losetup -b "$ss" -f --show "$img"); $S sfdisk -q --no-tell-kernel --no-reread "$l" > "$B/sf" 2>&1; $S losetup -d "$l"
	fi
	[ -n "${AFTER:-}" ] && eval "$AFTER"
	"$B/parttab" "$img" "$ss" | sort -n > "$B/ours"
	[ -s "$B/ours" ] || echo none > "$B/ours"
	if [ $KERNEL = 1 ]; then
		linux_says "$img" "$ss" > "$B/linux"; [ -s "$B/linux" ] || echo none > "$B/linux"
		cut -d' ' -f1-3 "$B/ours" > "$B/ours3"
		if ! diff "$B/linux" "$B/ours3" > "$B/diff"; then
			echo "[parttab] FAIL $n: Linux (<) and Ranix (>) differ"; sed 's/^/    /' "$B/diff" | head -12; FAIL=$((FAIL+1)); return
		fi
	fi
	partx -S "$ss" -rgo NR,START,UUID "$img" 2> /dev/null | awk '{ print $1, $2, $3 == "" ? "-" : $3 }' | sort -n > "$B/px"
	if [ "$ss" = 512 ] && ! diff "$B/px" <(awk '$1 != "none" { print $1, $2, $4 }' "$B/ours") > "$B/diff"; then
		echo "[parttab] FAIL $n: util-linux (<) and Ranix (>) differ"; sed 's/^/    /' "$B/diff" | head -12; FAIL=$((FAIL+1)); return
	fi
	PASS=$((PASS+1))
}

# the Debian installer's own layout on a BIOS machine: root, then swap inside an extended partition
try debian-installer 512 <<< $'label: dos\nlabel-id: 0x5eed1234\nstart=2048,size=400000,type=83,bootable\nstart=404046,size=90000,type=5\nstart=404048,size=80000,type=82\n'
try slots-with-gaps 512 <<< $'label: dos\nlabel-id: 0x1\n/dev/x1: start=2048,size=20480,type=83\n/dev/x3: start=40960,size=20480,type=7\n/dev/x4: start=81920,size=300000,type=f\n/dev/x5: start=83968,size=10000,type=83\n/dev/x6: start=100000,size=20000,type=b\n/dev/x7: start=130000,size=20000,type=82\n'
try extended-first 512 <<< $'label: dos\nlabel-id: 0xdeadbeef\n/dev/x1: start=2048,size=200000,type=85\n/dev/x2: start=300000,size=10000,type=83\n/dev/x5: start=4096,size=8192,type=83\n/dev/x6: start=16384,size=8192,type=83\n'
try extended-empty 512 <<< $'label: dos\nlabel-id: 0xabc\n/dev/x1: start=2048,size=200000,type=5\n'
try cloud-image-gpt 512 <<< $'label: gpt\n/dev/x1: start=262144,size=200000,type=L\n/dev/x14: start=2048,size=6144,type=21686148-6449-6E6F-744E-656564454649\n/dev/x15: start=8192,size=250000,type=U\n'
try gpt-sparse 512 <<< $'label: gpt\n/dev/x2: start=2048,size=6144\n/dev/x5: start=10240,size=6144\n/dev/x128: start=20480,size=6144\n'
try logical-4k-sectors 4096 <<< $'label: dos\nlabel-id: 0x77\n/dev/x1: start=256,size=1000,type=83\n/dev/x2: start=2048,size=30000,type=5\n/dev/x5: start=2304,size=1000,type=83\n/dev/x6: start=4096,size=1000,type=82\n'
# no disk signature: Linux gives no PARTUUID and util-linux none either
AFTER='printf "\0\0\0\0" | dd of="$img" bs=1 seek=440 conv=notrunc status=none' \
	try no-signature 512 <<< $'label: dos\nstart=2048,size=20480,type=83'
# a chain that leaves the disk, and a chain sector without the signature: what comes before stays
AFTER='printf "\377\377\377\177" | dd of="$img" bs=1 seek=$((2048*512+446+16+8)) conv=notrunc status=none' \
	try chain-off-the-disk 512 <<< $'label: dos\nlabel-id: 0x9\n/dev/x1: start=2048,size=100000,type=5\n/dev/x5: start=4096,size=2000,type=83\n/dev/x6: start=10240,size=2000,type=83'
AFTER='printf "\0\0" | dd of="$img" bs=1 seek=$((8192*512+510)) conv=notrunc status=none' \
	try chain-unsigned 512 <<< $'label: dos\nlabel-id: 0x9\n/dev/x1: start=2048,size=100000,type=5\n/dev/x5: start=4096,size=2000,type=83\n/dev/x6: start=10240,size=2000,type=83'

# layouts nobody thought of: 1 to 3 primaries in any slots, an extended one with up to 12 inside, some deleted again
RANDOM=${SEED:-4711}
for i in $(seq "${ROUNDS:-24}"); do
	x=$((RANDOM % 4 + 1)); at=2048; s="label: dos\nlabel-id: 0x$(printf %x $((RANDOM * 65536 + RANDOM + 1)))\n"
	for p in 1 2 3 4; do
		if [ $p = $x ]; then
			n=$((RANDOM % 13)); size=$((n * 12288 + 8192)); s="$s/dev/x$p: start=$at,size=$size,type=$([ $((RANDOM % 2)) = 0 ] && echo 5 || echo f)\n"
			q=$at; for k in $(seq 5 $((4 + n))); do s2="${s2:-}/dev/x$k: start=$((q + 2048 + RANDOM % 2000)),size=$((RANDOM % 6000 + 1)),type=83\n"; q=$((q + 12288)); done
			at=$((at + size))
		elif [ $((RANDOM % 3)) != 0 ]; then size=$((RANDOM % 9000 + 1)); s="$s/dev/x$p: start=$at,size=$size,type=83\n"; at=$((at + 10240)); fi
	done
	del=; [ "${n:-0}" -gt 2 ] && del="sfdisk -q --no-tell-kernel --delete \"\$img\" $((5 + RANDOM % n)) > /dev/null 2>&1"
	AFTER=$del try "random-$i" 512 < <(printf "$s${s2:-}"); s2=
done
[ $((PASS + FAIL)) -ge $((10 + ${ROUNDS:-24})) ] || [ $KERNEL = 0 ] || { echo "[parttab] FAIL: only $((PASS + FAIL)) cases ran"; FAIL=$((FAIL+1)); }
echo "[parttab] $PASS passed, $FAIL failed$([ $KERNEL = 1 ] && echo " (against Linux $(uname -r) and util-linux)")"
[ $FAIL = 0 ]
