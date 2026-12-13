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
#   G  root=/dev/vdz              a clear stop: "VFS: Cannot open root device"
#
# Needs gcc (static), mkfs.ext4 with -d, sfdisk, grub-mkrescue, cpio, qemu (KVM
# if present). Not part of tests/ranix_test.sh: each case is its own boot with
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

# an initramfs whose /init says RDINIT-OK
mkdir -p "$B/rd"; cp "$B/init-rd" "$B/rd/init"
(cd "$B/rd" && find . -print0 | cpio --null -o -H newc --owner=0:0 > "$B/rd.cpio" 2>/dev/null)

# boot NAME DISK "CMDLINE" [initramfs]
boot() {
	local name=$1 disk=$2 cmd=$3 rd=${4:-}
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
		rm -f "$B/$name.log"
		timeout "${QT:-90}" $QEMU $ACCEL -smp 2 -m 512M -display none -no-reboot -serial file:"$B/$name.log" \
		    -boot d -cdrom "$B/$name.iso" -drive file="$disk",if=virtio,format=raw >"$B/$name.qemu" 2>&1
		[ -s "$B/$name.log" ] && break
		echo "[rootboot] $name: qemu did not start (try $try): $(head -1 "$B/$name.qemu")"
		sleep 10
	done
	[ -f "$B/$name.log" ] || : > "$B/$name.log"
	rm -f "$B/$name.iso"
	tr -d '\r' < "$B/$name.log" > "$B/$name.txt"
	echo "--- $name: $cmd"
	grep -a -E "VFS:|devtmpfs:|init: starting|Waiting for root|ROOTBOOT|RDINIT|block: .* root device|Please append|Kernel panic|PANIC|Unable to mount" "$B/$name.txt" | head -12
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
	"Please append a correct \"root=\" boot option" "vda \(vblk0\)" "Unable to mount root fs"

echo "[rootboot] $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
