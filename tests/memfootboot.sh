#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# What a guest at rest costs its host. The guest's memory is a file on tmpfs, so
# the file's blocks are exactly the pages the guest ever touched. The buddy
# allocator stamped every free page while it started, so a virtual machine of any
# size took all of its memory from the host before it ran a program (1023 MB of
# 1024); Linux 6.1 takes 124 MB there. A kernel with nothing but an init that
# sleeps must stay under a quarter of the guest's memory.
#
# Usage: bash tests/memfootboot.sh   (after make ARCH=x86_64 kernel; needs gcc, KVM and room in /dev/shm)
#   ELF=FILE another kernel; LINUX=BZIMAGE the same measure of a Linux kernel
set -u
cd "$(dirname "$0")/.."
ELF=${ELF:-build/ranix.elf}; MB=${MB:-1024}
B=$(mktemp -d "${TMPDIR:-/tmp}/memfoot.XXXXXX"); R=$(mktemp -d /dev/shm/memfoot.XXXXXX)
trap 'rm -rf "$B" "$R"' EXIT
mkdir -p "$B/root" "$B/iso/boot/grub"
cat > "$B/init.c" <<'C'
#include <fcntl.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <unistd.h>
int main(void)
{
	mkdir("/dev", 0755);
	mount("devtmpfs", "/dev", "devtmpfs", 0, 0);
	int fd = open("/dev/console", O_RDWR);
	if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); }
	sleep(3);
	puts("AT REST"); fflush(stdout);
	sleep(3);
	reboot(RB_POWER_OFF);
	for (;;) pause();
}
C
gcc -static -O2 -o "$B/root/init" "$B/init.c" || exit 1
(cd "$B/root" && find . | cpio -o -H newc --owner=0:0 2>/dev/null > ../iso/boot/init.cpio)
if [ -n "${LINUX:-}" ]; then
	BOOT=(-kernel "$LINUX" -initrd "$B/iso/boot/init.cpio" -append "console=ttyS0 quiet panic=1")
else
	cp "$ELF" "$B/iso/boot/ranix.elf"
	printf 'set timeout=0\nmenuentry "R" {\n multiboot2 /boot/ranix.elf console=ttyS0 panic=1\n module2 /boot/init.cpio\n}\n' > "$B/iso/boot/grub/grub.cfg"
	grub-mkrescue -o "$B/o.iso" "$B/iso" >/dev/null 2>&1
	BOOT=(-boot d -cdrom "$B/o.iso")
fi
timeout 90 qemu-system-x86_64 -enable-kvm -cpu host -smp 2 -m "${MB}M" -display none -no-reboot -nic none \
	-object memory-backend-file,id=ram,size="${MB}M",mem-path="$R/ram",share=on -machine memory-backend=ram \
	-serial file:"$B/log" "${BOOT[@]}" >/dev/null 2>&1 &
q=$!
for _ in $(seq 400); do grep -aq "AT REST" "$B/log" 2>/dev/null && break; kill -0 $q 2>/dev/null || break; sleep 0.2; done
if ! grep -aq "AT REST" "$B/log" 2>/dev/null; then
	tr -d '\r' < "$B/log" 2>/dev/null | tail -5; kill $q 2>/dev/null; echo "[memfootboot] FAIL: no init"; exit 1
fi
kb=$(($(stat -c %b "$R/ram") / 2))
wait $q
echo "[memfootboot] the guest at rest took $((kb / 1024)) MB of $MB from its host"
[ $kb -lt $((MB * 1024 / 4)) ] && { echo "[memfootboot] PASS"; exit 0; }
echo "[memfootboot] FAIL"; exit 1
