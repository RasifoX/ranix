#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# A disk whose driver can move (docs/DOMAINS.md), as no suite machine has one:
# one that takes 20 s for every request, and one whose driver starts no more.
# A virtio disk and an NVMe one. About ten minutes, nearly all of it waiting. test_diskmove says what must be.
#
# Usage: bash tests/diskslowboot.sh   (after make build/ranix.elf with CONFIG_DOMAIN=y)
set -u
cd "$(dirname "$0")/.."
QEMU=${QEMU_CMD:-qemu-system-x86_64}
KVM=; [ -w /dev/kvm ] && KVM="-enable-kvm -cpu host"
B=build/diskslowboot
. scripts/qemu-awake.sh
rm -rf "$B"
fail=0

# run NAME MODE DRIVE DISK: MODE of test_diskmove on DISK, in a guest that has DRIVE
run() {
	mkdir -p "$B/$1/root/"{dev,proc,sys} "$B/$1/iso/boot/grub"
	${CC:-gcc} -static -O2 -w -o "$B/$1/root/test_diskmove" userspace/test_diskmove.c -lpthread || exit 1
	cat > "$B/$1/init.c" <<EOF
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <unistd.h>
int main(void)
{
	mount("proc", "/proc", "proc", 0, 0);
	mount("devtmpfs", "/dev", "devtmpfs", 0, 0);
	mount("sysfs", "/sys", "sysfs", 0, 0);
	if (!fork()) { execl("/test_diskmove", "test_diskmove", "$2", "$4", (char *)0); _exit(127); }
	wait(0);
	reboot(RB_POWER_OFF);
	for (;;) pause();
}
EOF
	${CC:-gcc} -static -O2 -w -o "$B/$1/root/init" "$B/$1/init.c" || exit 1
	(cd "$B/$1/root" && find . -print0 | cpio --null -o -H newc --owner=0:0 > ../iso/boot/initramfs.cpio 2>/dev/null)
	cp build/ranix.elf "$B/$1/iso/boot/ranix.elf"
	printf 'set timeout=0\nmenuentry "Ranix" {\n  multiboot2 /boot/ranix.elf quiet ranix.disk.rw=all ranix.test_hooks\n  module2 /boot/initramfs.cpio\n}\n' > "$B/$1/iso/boot/grub/grub.cfg"
	grub-mkrescue -o "$B/$1.iso" "$B/$1/iso" >/dev/null 2>&1
	AWAKE=; case $4 in nvme*) qemu_awake "$B/$1";; esac
	timeout 900 $QEMU $KVM -smp 2 -m 512M -display none -no-reboot -nic none -serial file:"$B/$1.log" -boot d -cdrom "$B/$1.iso" $3 $AWAKE
	tr -d '\r' < "$B/$1.log" | grep -a 'after\|FAIL\|^OK\|panic' | sed "s/^/[diskslowboot] $1: /"
}

SLOW="-blockdev driver=null-co,node-name=d,size=67108864,read-zeroes=on,latency-ns=20000000000"
DEAD="-blockdev driver=null-co,node-name=d,size=67108864,read-zeroes=on"
run virtio-dead dead "$DEAD -device virtio-blk-pci,drive=d" vda &
run nvme-dead dead "$DEAD -device nvme,drive=d,serial=dead" nvme0n1 &
run nvme-slow slow "$SLOW -device nvme,drive=d,serial=slow,logical_block_size=4096,physical_block_size=4096" nvme0n1 &
run virtio-slow slow "$SLOW -device virtio-blk-pci,drive=d" vda &
wait
for n in virtio-dead nvme-dead nvme-slow virtio-slow; do tr -d '\r' < "$B/$n.log" | grep -aq '^OK$' || fail=1; done
rm -rf "$B"
[ $fail = 0 ] && echo "[diskslowboot] PASS" || echo "[diskslowboot] FAIL"
exit $fail
