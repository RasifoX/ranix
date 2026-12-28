#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# A disk the ext4 driver refuses to write can never be made writable, whichever way
# it is mounted, and one that is only asked to be read-only is not written before a
# remount. A guest (guard.c is its init) tries every way on images with damaged or
# foreign logs; the images are compared afterwards and held to e2fsck. A second boot
# goes on with the same images and has its power cut in the middle of writes.
#
# Usage: ELF=build/ranix.elf bash tests/ext4guard/run.sh   (x86_64 guest; KEEP=1 keeps the images)
# ONLY="NAME..." takes these disks alone. RUN: a command put before qemu.
set -u
D=$(cd "$(dirname "$0")" && pwd)
ELF=${ELF:-$D/../../build/ranix.elf}
QEMU=${QEMU_CMD:-qemu-system-x86_64}
for t in mkfs.ext4 debugfs e2fsck python3 grub-mkrescue "$QEMU"; do
	command -v "$t" >/dev/null 2>&1 || { echo "ext4guard: SKIP (no $t)"; exit 0; }
done
O=$(mktemp -d)
if [ -n "${KEEP:-}" ]; then echo "ext4guard: images in $O"; else trap 'rm -rf "$O"' EXIT; fi
fails=0
fail() { echo "FAIL: $*"; fails=$((fails + 1)); }
head -c 81920 /dev/urandom > "$O/tx1"; head -c 81920 /dev/urandom > "$O/tx2"
head -c 20000 /dev/urandom > "$O/old"

DISKS=""
new() {   # name mkfs-args: a disk with /old and /dir
	img=$O/$1.img; label=$1; shift
	mkfs.ext4 -q -F -b 4096 -L "$label" -O ^orphan_file "$@" "$img" 64M || exit 1
	printf 'write %s old\nea_set old user.keep v\nmkdir dir\n' "$O/old" | debugfs -w -f - "$img" >/dev/null 2>&1
	e2fsck -fn "$img" >/dev/null 2>&1 || { echo "ext4guard: $img not clean at the start"; exit 1; }
}
use() { cp "$O/$1.img" "$O/$1.before"; DISKS="$DISKS $1"; }
want() { [ -z "${ONLY:-}" ] || [[ " $ONLY " == *" $1 "* ]]; }
logged() {   # name [revoke]: two transactions pending, 20 free blocks each; the second may revoke ten of the first's
	new "$1"
	B=$(debugfs -R "ffb 20 9000" "$img" 2>/dev/null | sed 's/.*: //' | awk '{ print $1 }')
	r=""; [ "${2:-}" = revoke ] && r="-r $B-$((B + 9))"
	printf 'jo -c -v 3\njw -b %s %s\njc\njo\njw %s -b %s %s\njc\n' "$B-$((B + 19))" "$O/tx1" "$r" "$((B + 100))-$((B + 119))" "$O/tx2" |
		debugfs -w -f - "$img" >/dev/null 2>&1
	dumpe2fs -h "$img" 2>/dev/null | grep -q needs_recovery || { echo "ext4guard: no pending log made"; exit 1; }
}
edit() { python3 -I "$D/logedit.py" "$O/$1.img" "${@:2}" || exit 1; }

want HALF       && { logged HALF; edit HALF nocommit 2; use HALF; }
want HALFREVOKE && { logged HALFREVOKE revoke; use HALFREVOKE; }
want BADBLOCK   && { logged BADBLOCK; edit BADBLOCK badblock; use BADBLOCK; }
want BADREVSUM  && { logged BADREVSUM revoke; edit BADREVSUM revokesum; use BADREVSUM; }
want BADREVLEN  && { logged BADREVLEN revoke; edit BADREVLEN revokelen 4093; use BADREVLEN; }
want BADREVLEN0 && { logged BADREVLEN0 revoke; edit BADREVLEN0 revokelen 4294967295; use BADREVLEN0; }
want BADLOGFEAT && { logged BADLOGFEAT; edit BADLOGFEAT feature 0x40; use BADLOGFEAT; }
want BADLOGIDLE && { new BADLOGIDLE; python3 -I - "$img" <<'P'
import subprocess, sys
b = int(subprocess.run(["debugfs", "-R", "bmap <8> 0", sys.argv[1]], capture_output=True, text=True).stdout.split()[0])
f = open(sys.argv[1], "r+b"); f.seek(b * 4096 + 0x28); f.write(b"\0\0\0\x40")   # no checksum in this log yet
P
	use BADLOGIDLE; }
want BADROCOMP  && { new BADROCOMP; debugfs -w -R "ssv feature_ro_compat 0x4000046b" "$img" >/dev/null 2>&1; use BADROCOMP; }
want BADINCOMP  && { new BADINCOMP; debugfs -w -R "ssv feature_incompat 0x400002c2" "$img" >/dev/null 2>&1; use BADINCOMP; }
# a log that may be replayed on a filesystem that may not be written after it
want BADROLOG   && { logged BADROLOG; debugfs -w -R "ssv feature_ro_compat 0x4000046b" "$img" >/dev/null 2>&1; use BADROLOG; }
want BADORPHANS && { logged BADORPHANS; debugfs -w -R "ssv feature_ro_compat 0x1046b" "$img" >/dev/null 2>&1; use BADORPHANS; }
want BADSBLOG   && { logged BADSBLOG; cp "$img" "$O/sb.img"   # only the superblock in the log has the feature
	debugfs -w -R "ssv feature_ro_compat 0x4000046b" "$O/sb.img" >/dev/null 2>&1
	head -c 4096 "$O/sb.img" > "$O/sb.bin"; edit BADSBLOG instead 0 "$O/sb.bin"; use BADSBLOG; }
want ROCLEAN    && { new ROCLEAN; use ROCLEAN; }
want ROTHENRW   && { new ROTHENRW; use ROTHENRW; }
want CHECKEDNOLOG && { new CHECKEDNOLOG -O ^has_journal; debugfs -w -R "ssv state 0" "$img" >/dev/null 2>&1; use CHECKEDNOLOG; }
want CHECKEDERR && { new CHECKEDERR; debugfs -w -R "ssv state 3" "$img" >/dev/null 2>&1; use CHECKEDERR; }
want NOLOAD     && { logged NOLOAD; use NOLOAD; }
want ORPHAN     && { new ORPHAN; ino=$(debugfs -R "stat old" "$img" 2>/dev/null | awk '/^Inode:/ { print $2 }')
	debugfs -w -R "ssv last_orphan $ino" "$img" >/dev/null 2>&1; use ORPHAN; }

mkdir -p "$O/iso/boot/grub" "$O/root"
${CC:-gcc} -static -O2 -Wall -o "$O/root/init" "$D/guard.c" || exit 1
(cd "$O/root" && echo init | cpio -o -H newc --owner=0:0 2>/dev/null > "$O/iso/boot/initramfs.cpio")
cp "$ELF" "$O/iso/boot/ranix.elf"

guest() {   # log seconds disks...: QP is qemu
	log=$1 secs=$2; shift 2
	args=()   # these images and no other disk: ranix.disk.rw=all (the driver of a legacy virtio disk knows no serial)
	for d in "$@"; do
		args+=(-drive "file=$O/$d.img,if=none,id=$d,format=raw" -device "virtio-blk-pci,drive=$d")
	done
	printf 'set timeout=0\nmenuentry "Ranix" {\n multiboot2 /boot/ranix.elf ranix.disk.rw=all\n module2 /boot/initramfs.cpio\n}\n' > "$O/iso/boot/grub/grub.cfg"
	grub-mkrescue -o "$O/o.iso" "$O/iso" >/dev/null 2>&1 || exit 1
	${RUN:-} timeout "$secs" "$QEMU" -enable-kvm -cpu host -smp 4 -m 1G -display none -no-reboot -nic none -monitor none \
		-serial file:"$log" -boot d -cdrom "$O/o.iso" "${args[@]}" > "$O/qemu.out" 2>&1 &
	QP=$!
}
said() {   # log disks...: what the guest found; every disk must have been tried
	for d in "${@:2}"; do
		tr -d '\r' < "$1" | grep -aq "^GUARD DISK $d: \|^GUARD CUT" || fail "$d was not tried"
		case $d in BAD*) tr -d '\r' < "$1" | grep -aq "^GUARD DISK $d: [0-9][0-9][0-9]" || fail "$d: hardly anything was tried" ;; esac
	done
	tr -d '\r' < "$1" | grep -a "^GUARD \(FAIL\|NOTE\|SAID\|DISK\)" | sort | uniq -c | sed 's/^ */  /' | head -"${LINES_MAX:-80}"
	n=$(tr -d '\r' < "$1" | grep -ac "^GUARD FAIL")
	[ "$n" -eq 0 ] || fail "$n changes or answers in the guest"
	grep -aqi "kernel panic\|BUG:" "$1" && fail "the guest's kernel fell over"
}
stray() {   # name: blocks that differ, but for those its log names
	python3 -I - "$O/$1.before" "$O/$1.img" $(python3 -I "$D/logedit.py" "$O/$1.before" blocks) <<'P'
import sys
a, b, ok = open(sys.argv[1], "rb").read(), open(sys.argv[2], "rb").read(), {int(x) for x in sys.argv[3:]}
print(*[i for i in range(len(a) // 4096) if a[i*4096:i*4096+4096] != b[i*4096:i*4096+4096] and i not in ok])
P
}
untouched() {   # name when
	if cmp -s "$O/$1.before" "$O/$1.img"; then echo "  $1: byte for byte as it was ($2)"
	else fail "$1 was written ($2): $(cmp -l "$O/$1.before" "$O/$1.img" | wc -l) bytes differ"; fi
}

guest "$O/log1" "${SECS:-300}" $DISKS
wait $QP
grep -aq "GUARD DONE" "$O/log1" || { fail "the guest did not finish"; tail -20 "$O/log1"; }
said "$O/log1" $DISKS
bads=""
for d in $DISKS; do
	case $d in
	BADBLOCK)   # as Linux and e2fsck: the sound blocks go home, the log stays, and that is all
		s=$(stray $d)
		[ -z "$s" ] && echo "  $d: only blocks its log names were written" || fail "$d: blocks $s written"
		dumpe2fs -h "$O/$d.img" 2>/dev/null | grep -q needs_recovery || fail "$d: the log was dropped"
		cp "$O/$d.img" "$O/$d.before"; bads="$bads $d" ;;
	BADROLOG|BADORPHANS|BADSBLOG)   # the replay and the log's superblock, nothing else
		s=$(stray $d); j=$(debugfs -R "bmap <8> 0" "$O/$d.before" 2>/dev/null)
		[ "$s" = "$j" ] && echo "  $d: replayed, nothing else written" || fail "$d: blocks $s written, wanted $j"
		cp "$O/$d.img" "$O/$d.before"; bads="$bads $d" ;;
	BAD*) untouched $d "first boot"; bads="$bads $d" ;;
	ROCLEAN) untouched $d "first boot" ;;
	NOLOAD) cmp -s "$O/$d.before" "$O/$d.img" && echo "  $d: not written" || echo "  NOTE $d: mount -o ro,noload replayed the log" ;;
	*)	e2fsck -fn "$O/$d.img" > "$O/fsck" 2>&1 && echo "  $d: e2fsck -fn: clean" || { fail "$d: e2fsck -fn:"; sed 's/^/    /' "$O/fsck" | head -12; } ;;
	esac
	case $d in CHECKED*)   # or every boot checks it again
		st=$(dumpe2fs -h "$O/$d.img" 2>/dev/null | sed -n 's/^Filesystem state: *//p')
		[ "$st" = clean ] && echo "  $d: clean, as e2fsck left it" || fail "$d: '$st' after e2fsck had marked it clean" ;;
	esac
	case $d in HALF*)   # the first transaction is home (what the second revokes of it is not); the cut one is not
		B=$(debugfs -R "ffb 20 9000" "$O/$d.before" 2>/dev/null | sed 's/.*: //' | awk '{ print $1 }')
		sk=0; [ $d = HALFREVOKE ] && sk=10
		cmp -s <(dd if="$O/$d.img" bs=4096 skip=$((B + sk)) count=$((20 - sk)) 2>/dev/null) <(dd if="$O/tx1" bs=4096 skip=$sk 2>/dev/null) || fail "$d: transaction 1 not replayed"
		cmp -s <(dd if="$O/$d.img" bs=4096 skip=$((B + 100)) count=20 2>/dev/null) "$O/tx2"; two=$?
		if [ $d = HALF ]; then [ $two -ne 0 ] || fail "$d: a transaction without its commit was replayed"
		else
			[ $two -eq 0 ] || fail "$d: transaction 2 not replayed"
			cmp -s <(dd if="$O/$d.img" bs=4096 skip=$B count=10 2>/dev/null) <(dd if="$O/$d.before" bs=4096 skip=$B count=10 2>/dev/null) || fail "$d: revoked blocks were written"
		fi
	esac
done

if want CUT; then
	new CUT; use CUT
	guest "$O/log2" "${SECS:-300}" $bads CUT
	for i in $(seq 1 "${SECS:-300}"); do grep -aq "GUARD CUT" "$O/log2" 2>/dev/null && break; kill -0 $QP 2>/dev/null || break; sleep 1; done
	sleep 4.3
	Q=$(pgrep -P $QP | head -1); kill -9 ${Q:-$QP}; wait $QP 2>/dev/null
	grep -aq "GUARD CUT" "$O/log2" || { fail "the second guest did not come to its writes"; tail -20 "$O/log2"; }
	said "$O/log2" $bads
	for d in $bads; do untouched $d "second boot"; done
	dumpe2fs -h "$O/CUT.img" 2>/dev/null | grep -q needs_recovery || fail "CUT: no pending log after the power cut"
	e2fsck -fy "$O/CUT.img" > "$O/fsck" 2>&1
	grep -q "recovering journal" "$O/fsck" || fail "CUT: e2fsck replayed nothing"
	grep -v "recovering journal\|^Pass\|files (\|^e2fsck\|FILE SYSTEM WAS MODIFIED\|^ *$" "$O/fsck" | head -8
	e2fsck -fn "$O/CUT.img" >/dev/null 2>&1 && echo "  CUT: replayed by e2fsck, clean" || fail "CUT: not clean after the replay"
	[ "$(debugfs -R "cat written" "$O/CUT.img" 2>/dev/null | wc -c)" -eq 63000 ] || fail "CUT: what was fsynced is not there"
fi
if [ $fails -ne 0 ]; then echo "ext4guard: $fails FAILED"; exit 1; fi
echo "ext4guard: OK"
