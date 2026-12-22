#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# Linux's boot protocol for the first program (kernel/main.c start_init,
# kernel/rootfs.c): with no initramfs, root= names a disk that is mounted as /
# and /sbin/init runs from it; an initramfs /init runs before any of that.
#
#   A  root=/dev/vda              whole-disk ext4, ro (the default); init writes
#                                 after "mount -o remount,rw /"
#   B  root=UUID=... rw           the same disk by its file system UUID, rw; what
#                                 boot A wrote is there (it reached the disk)
#   C  root=/dev/vda1 rootwait rootfstype=ext4   an MBR partition by Linux name
#   D  root=PARTUUID=SSSSSSSS-01  the same partition by its MBR PARTUUID
#   E  root=LABEL=rbpart          the same partition by its file system label
#   F  initramfs with /init       RDINIT-OK, root= left to it (not mounted)
#   G  root=/dev/vdz              a clear stop: "VFS: Cannot open root device",
#                                 and the disks seen are on the panic screen
#   H  root=UUID=... on a USB stick (xHCI) whose GPT has a hybrid MBR listing
#                                 only the first partition and the entry array
#                                 at LBA 64: GPT wins, no rootwait needed
#   I  the same image on a stick with 4 KB logical sectors (the table counts
#                                 512-byte ones, as every built image does)
#   J  root=PARTLABEL=... on a stick plugged in after the kernel started
#                                 looking, no rootwait: the default wait finds it
#   K  an initramfs with no init and no root=: the stop says what was tried,
#                                 what the initramfs held and init=/rdinit=
#   L  root=/dev/vda6             a logical partition of an MBR disk, by Linux's
#                                 number: 5 is the first in the extended one
#   M  root=PARTUUID=SSSSSSSS-06 rw ranix.disk.rw=partuuid:SSSSSSSS-06   the same
#                                 by its MBR PARTUUID, and writable by that name
#   N  root=/dev/sata0p1          the name kernels before Linux's numbers gave
#                                 the second partition of a SATA disk
#   O  root= after 1500 bytes of other options (Linux keeps 2048 on x86)
#
# Needs gcc (static), mkfs.ext4 with -d, sfdisk, sgdisk, grub-mkrescue, cpio,
# python3, qemu (KVM if present). Not part of tests/ranix_test.sh: each case is its own boot with
# its own disk and no initramfs.
#
# Usage: bash tests/rootboot.sh [ELF]   (default build/ranix.elf)
set -u
cd "$(dirname "$0")/.."
ELF=${1:-build/ranix.elf}
QEMU=${QEMU_CMD:-qemu-system-x86_64}
ACCEL=""; [ -w /dev/kvm ] && ACCEL="-enable-kvm -cpu host -machine kernel-irqchip=split"   # split: as /work/onetest.sh, a Ranix KVM host has no in-kernel irqchip
B=$(mktemp -d "${TMPDIR:-/tmp}/rootboot.XXXXXX")
trap 'rm -rf "$B"' EXIT
PASS=0; FAIL=0
export PATH="$PATH:/sbin:/usr/sbin"

cat > "$B/init.c" <<'EOF'
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/reboot.h>
static int try_write(void)
{
	int fd = open("/rootboot-w", O_CREAT | O_WRONLY | O_TRUNC, 0644);
	if (fd < 0) return -errno;
	int ok = write(fd, "written\n", 8) == 8;
	close(fd);
	return ok ? 0 : -EIO;
}
int main(int argc, char **argv)
{
	(void)argc;
	printf("%s pid=%d argv0=%s seen-before=%s\n", TAG, getpid(), argv[0],
	       access("/rootboot-w", F_OK) == 0 ? "yes" : "no");
	if (TAG[0] == 'R' && TAG[1] == 'O') {
		int r = try_write();
		printf("ROOTBOOT-WRITE %s\n", r == 0 ? "rw" : r == -EROFS ? "erofs" : strerror(-r));
		if (r == -EROFS) {
			int m = mount(NULL, "/", NULL, MS_REMOUNT, NULL);
			r = m ? -errno : try_write();
			printf("ROOTBOOT-REMOUNT %s\n", m ? strerror(errno) : r == 0 ? "rw" : strerror(-r));
		}
	}
	fflush(stdout);
	sync();
	reboot(RB_POWER_OFF);
	return 0;
}
EOF
gcc -static -O2 -DTAG='"ROOTBOOT-OK"' -o "$B/init-root" "$B/init.c" || { echo "[rootboot] FAIL: gcc -static"; exit 1; }
gcc -static -O2 -DTAG='"RDINIT-OK"' -o "$B/init-rd" "$B/init.c" || exit 1

# the root file system: /sbin/init and an empty /dev for devtmpfs
mkdir -p "$B/root/sbin" "$B/root/dev" "$B/root/proc"
cp "$B/init-root" "$B/root/sbin/init"
UUID=5b0e3c1a-7d42-4e8f-9a61-0c2d3e4f5a6b
mkfs.ext4 -q -F -U $UUID -L rbdisk -d "$B/root" "$B/whole.img" 32M || { echo "[rootboot] FAIL: mkfs.ext4 -d"; exit 1; }
# an MBR disk whose first partition (1 MiB in) holds the same tree
mkfs.ext4 -q -F -L rbpart -d "$B/root" "$B/part.fs" 30M || exit 1
truncate -s 32M "$B/part.img"
printf 'label: dos\nlabel-id: 0x5eed1234\nstart=2048, type=83\n' | sfdisk -q "$B/part.img" >/dev/null || exit 1
dd if="$B/part.fs" of="$B/part.img" bs=1M seek=1 conv=notrunc status=none
rm -f "$B/part.fs"

# an MBR disk as the Debian installer of old makes it: a primary partition, an
# extended one, and in that a small logical partition (5) and the root (6)
mkfs.ext4 -q -F -L rblogical -d "$B/root" "$B/log.fs" 24M || exit 1
truncate -s 40M "$B/logical.img"
printf 'label: dos\nlabel-id: 0x5eed5678\nunit: sectors\n1 : start=2048, size=8192, type=83\n2 : start=12288, type=5\n5 : start=14336, size=8192, type=82\n6 : start=24576, size=49152, type=83\n' |
	sfdisk -q "$B/logical.img" >/dev/null || { echo "[rootboot] FAIL: sfdisk, logical partitions"; exit 1; }
dd if="$B/log.fs" of="$B/logical.img" bs=512 seek=24576 conv=notrunc status=none
rm -f "$B/log.fs"

# a USB stick image: GPT, entry array at LBA 64, bios-boot then the root; a
# hybrid MBR holds partition 1 only (what Ventoy-era tools and some image
# writers leave), so a parser that believed the MBR would miss the root
UUID2=7c1f4d2b-8e53-4f90-ab72-1d3e4f5a6b7c
mkfs.ext4 -q -F -b 4096 -U $UUID2 -L rbusb -d "$B/root" "$B/usb.fs" 28M || exit 1
truncate -s 32M "$B/usb.img"
sgdisk -Z -j 64 -n1:2048:4095 -t1:EF02 -c1:bios-boot -n2:4096:0 -t2:8300 -c2:rbusbroot "$B/usb.img" >/dev/null || { echo "[rootboot] FAIL: sgdisk"; exit 1; }
sgdisk -h 1 "$B/usb.img" >/dev/null || exit 1
dd if="$B/usb.fs" of="$B/usb.img" bs=512 seek=4096 conv=notrunc status=none
rm -f "$B/usb.fs"

# an initramfs with a file but no init anywhere
mkdir -p "$B/rdn/etc"; echo ranix > "$B/rdn/etc/hostname"
(cd "$B/rdn" && find . -print0 | cpio --null -o -H newc --owner=0:0 > "$B/rdn.cpio" 2>/dev/null)

# an initramfs whose /init says RDINIT-OK
mkdir -p "$B/rd"; cp "$B/init-rd" "$B/rd/init"
(cd "$B/rd" && find . -print0 | cpio --null -o -H newc --owner=0:0 > "$B/rd.cpio" 2>/dev/null)

# boot NAME DISK "CMDLINE" [initramfs]
# DEV= replaces the virtio disk with other -device arguments (DISK is then
# drive "d0"); PLUG= is a monitor command sent once the kernel prints "Waiting".
boot() {
	local name=$1 disk=$2 cmd=$3 rd=${4:-}
	local devs="-drive file=$disk,if=virtio,format=raw"
	[ -n "${DEV:-}" ] && devs="-drive file=$disk,if=none,id=d0,format=raw $DEV"
	[ -n "${PLUG:-}" ] && devs="$devs -monitor unix:$B/mon,server,nowait"
	local I="$B/iso-$name"
	mkdir -p "$I/boot/grub"
	cp "$ELF" "$I/boot/ranix.elf"
	if [ -n "$rd" ]; then
		cp "$rd" "$I/boot/initramfs.cpio"
		printf 'set timeout=0\nset default=0\nmenuentry "Ranix" {\n  multiboot2 /boot/ranix.elf %s\n  module2 /boot/initramfs.cpio\n}\n' "$cmd" > "$I/boot/grub/grub.cfg"
	else
		printf 'set timeout=0\nset default=0\nmenuentry "Ranix" {\n  multiboot2 /boot/ranix.elf %s\n}\n' "$cmd" > "$I/boot/grub/grub.cfg"
	fi
	grub-mkrescue -o "$B/$name.iso" "$I" >/dev/null 2>&1
	rm -rf "$I"
	# a busy host can refuse qemu its threads: try again, then say so
	for try in 1 2 3; do
		rm -f "$B/$name.log" "$B/mon"
		timeout "${QT:-90}" $QEMU $ACCEL -smp 2 -m 512M -display none -no-reboot -serial file:"$B/$name.log" \
		    -boot d -cdrom "$B/$name.iso" $devs >"$B/$name.qemu" 2>&1 &
		local qp=$!
		if [ -n "${PLUG:-}" ]; then
			for i in $(seq 1 "${QT:-90}"); do
				grep -aq "Waiting" "$B/$name.log" 2>/dev/null && break
				kill -0 $qp 2>/dev/null || break
				sleep 1
			done
			sleep 2   # past the moment a kernel without the wait gives up
			python3 - "$B/mon" "$PLUG" <<'PY'
import socket, sys, time
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); time.sleep(0.3)
s.sendall(sys.argv[2].encode() + b"\n"); time.sleep(1)
PY
		fi
		wait $qp
		[ -s "$B/$name.log" ] && break
		echo "[rootboot] $name: qemu did not start (try $try): $(head -1 "$B/$name.qemu")"
		sleep 10
	done
	[ -f "$B/$name.log" ] || : > "$B/$name.log"
	rm -f "$B/$name.iso"
	tr -d '\r' < "$B/$name.log" > "$B/$name.txt"
	echo "--- $name: $cmd"
	grep -a -E "VFS:|devtmpfs:|init: starting|Waiting|appeared after|ROOTBOOT|RDINIT|block: .* root device|Please append|Kernel panic|PANIC|Unable to mount|stop |tried |initramfs |hint |gpt: .*sector" "$B/$name.txt" | head -16
}

check() {   # check NAME DESCRIPTION PATTERN...
	local name=$1 what=$2; shift 2
	for p in "$@"; do
		if ! grep -aqE "$p" "$B/$name.txt"; then
			echo "[rootboot] FAIL $name: $what (no '$p'); the log's end:"
			tail -15 "$B/$name.txt"; FAIL=$((FAIL+1)); return
		fi
	done
	echo "[rootboot] PASS $name: $what"; PASS=$((PASS+1))
}

boot A "$B/whole.img" "root=/dev/vda"
check A "root=/dev/vda, ro, remount rw" "VFS: Mounted root \(ext4 filesystem\) readonly on device" \
	"ROOTBOOT-OK pid=1 argv0=/sbin/init seen-before=no" "ROOTBOOT-WRITE erofs" "ROOTBOOT-REMOUNT rw"

boot B "$B/whole.img" "root=UUID=$UUID rw"
check B "root=UUID= rw, A's write survived" "VFS: Mounted root \(ext4 filesystem\) on device" \
	"ROOTBOOT-OK pid=1 argv0=/sbin/init seen-before=yes" "ROOTBOOT-WRITE rw"

boot C "$B/part.img" "root=/dev/vda1 rootwait rootfstype=ext4"
check C "root=/dev/vda1 rootwait rootfstype=ext4" "VFS: Mounted root \(ext4 filesystem\) readonly" "ROOTBOOT-OK pid=1"

boot D "$B/part.img" "root=PARTUUID=5eed1234-01 rw"
check D "root=PARTUUID=" "VFS: Mounted root \(ext4 filesystem\) on device" "ROOTBOOT-OK pid=1" "ROOTBOOT-WRITE rw"

boot E "$B/part.img" "root=LABEL=rbpart"
check E "root=LABEL=" "VFS: Mounted root \(ext4 filesystem\) readonly" "ROOTBOOT-OK pid=1"

boot F "$B/whole.img" "root=/dev/vda" "$B/rd.cpio"
check F "initramfs /init first" "RDINIT-OK pid=1 argv0=/init"
if grep -aq "VFS: Mounted root" "$B/F.txt"; then echo "[rootboot] FAIL F: root= was mounted though /init ran"; FAIL=$((FAIL+1)); fi

QT=40 boot G "$B/whole.img" "root=/dev/vdz"
check G "a wrong root= stops the boot saying why" "VFS: Cannot open root device \"vdz\"" \
	"Please append a correct \"root=\" boot option" "vda \((vblk0|vda)\)" "Unable to mount root fs" \
	"Waiting up to [0-9]+ s for root device" "root    root=/dev/vdz not found; the disks seen:" \
	"    vda \((vblk0|vda)\) 32 MB ext4 LABEL=rbdisk UUID=$UUID" "hint    rootwait"

XHCI="-device qemu-xhci,id=x"
DEV="$XHCI -device usb-storage,bus=x.0,drive=d0" boot H "$B/usb.img" "root=UUID=$UUID2"
# 8:2: the boot's scan and the USB driver's scan of the stick registered sda1
# twice, and sda2 became 8:3
check H "root=UUID= on a USB stick, hybrid MBR, GPT entries at LBA 64" \
	"VFS: Mounted root \(ext4 filesystem\) readonly on device 8:2\." "ROOTBOOT-OK pid=1"

# usb-storage keeps 512-byte blocks whatever it is told; usb-bot with a scsi-hd honours 4096
DEV="$XHCI -device usb-bot,bus=x.0,id=bot -device scsi-hd,bus=bot.0,scsi-id=0,lun=0,drive=d0,logical_block_size=4096,physical_block_size=4096" \
	boot I "$B/usb.img" "root=UUID=$UUID2"
check I "the same image on a 4 KB sector stick" "gpt: sd[a-z]: table in 512-byte sectors on a 4096-byte sector disk" \
	"VFS: Mounted root \(ext4 filesystem\) readonly" "ROOTBOOT-OK pid=1"

DEV="$XHCI" PLUG="device_add usb-storage,bus=x.0,drive=d0,id=stick" \
	boot J "$B/usb.img" "root=PARTLABEL=rbusbroot"
check J "a stick that appears after root= was first looked for, no rootwait" \
	"Waiting up to [0-9]+ s for root device PARTLABEL=rbusbroot" "root device sd[a-z]2 appeared after [0-9]+ ms" \
	"VFS: Mounted root \(ext4 filesystem\) readonly" "ROOTBOOT-OK pid=1"

QT=40 boot K "$B/whole.img" "ranix.noautomount" "$B/rdn.cpio"
check K "no init anywhere: what was tried and how to choose" "No working init found\." \
	"tried   /init \(initramfs\): not there" "tried   /sbin/init: not there" "tried   /bin/sh: not there" \
	"initramfs [0-9]+ KB, [0-9]+ files" "hint    init=PATH" "rdinit=PATH"
if grep -aq "Documentation/admin-guide" "$B/K.txt"; then echo "[rootboot] FAIL K: the old hint is still there"; FAIL=$((FAIL+1)); fi

boot L "$B/logical.img" "root=/dev/vda6"
check L "root= on a logical partition, by Linux's number" "VFS: Mounted root \(ext4 filesystem\) readonly on device" \
	"ROOTBOOT-OK pid=1" "ROOTBOOT-WRITE erofs"

boot M "$B/logical.img" "root=PARTUUID=5eed5678-06 rw ranix.disk.rw=partuuid:5eed5678-06"
check M "root=PARTUUID= on a logical partition, writable by that name" "VFS: Mounted root \(ext4 filesystem\) on device" \
	"ROOTBOOT-OK pid=1" "ROOTBOOT-WRITE rw"

DEV="-device ahci,id=ah -device ide-hd,bus=ah.0,drive=d0" boot N "$B/usb.img" "root=/dev/sata0p1"
check N "root= by an older Ranix's name for the partition" "VFS: Mounted root \(ext4 filesystem\) readonly on device" "ROOTBOOT-OK pid=1"

pad=$(printf 'pad%03d=0123456789012345678901 ' $(seq 1 50))
boot O "$B/whole.img" "$pad root=/dev/vda" | cut -c1-200
check O "root= after ${#pad} bytes of options" "VFS: Mounted root \(ext4 filesystem\) readonly on device" "ROOTBOOT-OK pid=1"

echo "[rootboot] $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
