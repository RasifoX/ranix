#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# To look at: in a QEMU guest a program writes a file and reads it back while the
# driver of its disk is broken, starts again, and is moved out of the kernel and
# back. Half a minute after the build; then the file system is checked from outside.
#
# Usage: bash scripts/flowdemo.sh [nvme]      a virtio disk, or an NVMe disk
# Needs clang, gcc, QEMU, grub-mkrescue, xorriso, cpio, e2fsprogs. The kernel is built
# with CONFIG_DOMAIN=y in build/flowdemo; the tree's own configuration and build stay.
set -eu
cd "$(dirname "$0")/.."
B=$PWD/build/flowdemo
. scripts/qemu-awake.sh
case "${1:-virtio}" in
virtio) DISK=vda DEVICE=virtio-blk-pci,drive=d0 ;;
nvme)   DISK=nvme0n1 DEVICE=nvme,drive=d0,serial=demo ;;
*)      echo "usage: bash scripts/flowdemo.sh [nvme]"; exit 2 ;;
esac
mkdir -p "$B/tree" "$B/root/"{dev,proc,sys,mnt} "$B/iso/boot/grub"
trap 'rm -rf "$B/root" "$B/iso" "$B/disk.img" "$B/demo.iso" "$B/screen" "$B/qmp.in" "$B/qmp.out"' EXIT

echo "building the kernel (build/flowdemo/build.log) ..."
tar cf - --exclude=./build --exclude=./.git --exclude=./.config --exclude=./include/generated . | tar xf - -C "$B/tree"
sed 's/^# CONFIG_DOMAIN is not set/CONFIG_DOMAIN=y/' defconfig > "$B/config"
cmp -s "$B/config" "$B/tree/.config" || cp "$B/config" "$B/tree/.config"
make -C "$B/tree" -j"${JOBS:-$(nproc)}" ARCH=x86_64 MUSL_CC_X86_64="${CC:-gcc}" build/ranix.elf > "$B/build.log" 2>&1 || { tail -5 "$B/build.log"; exit 1; }
${CC:-gcc} -static -O2 -DDISK="\"$DISK\"" -o "$B/root/init" userspace/flowdemo.c

truncate -s 512M "$B/disk.img"
mkfs.ext4 -q -F "$B/disk.img"
(cd "$B/root" && find . -print0 | cpio --null -o -H newc --owner=0:0 > ../iso/boot/initramfs.cpio 2>/dev/null)
cp "$B/tree/build/ranix.elf" "$B/iso/boot/ranix.elf"
printf 'set timeout=0\nmenuentry "Ranix" {\n  multiboot2 /boot/ranix.elf quiet ranix.disk.rw=all ranix.test_hooks\n  module2 /boot/initramfs.cpio\n}\n' > "$B/iso/boot/grub/grub.cfg"
grub-mkrescue -o "$B/demo.iso" "$B/iso" >/dev/null 2>&1

KVM=; [ -w /dev/kvm ] && KVM="-enable-kvm -cpu host"
AWAKE=; [ $DISK = vda ] || qemu_awake "$B"
timeout 120 "${QEMU_CMD:-qemu-system-x86_64}" $KVM -smp 4 -m 512M -display none -monitor none -no-reboot -nic none -serial stdio \
	-boot d -cdrom "$B/demo.iso" -drive "file=$B/disk.img,format=raw,if=none,id=d0" -device $DEVICE $AWAKE < /dev/null | tee "$B/screen" || true
grep -aq '^DEMO OK' "$B/screen" || { echo "the demo did not end well"; exit 1; }
e2fsck -fn "$B/disk.img" > "$B/e2fsck.log" 2>&1 || { echo "e2fsck: NOT CLEAN (build/flowdemo/e2fsck.log)"; exit 1; }
echo "e2fsck: clean"
