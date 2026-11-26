#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# A long mutex wait names where it waited and where the lock was taken, as
# function+offset, so a log from a machine far away reads without the build's
# ELF. ranix.wdtest=mutex holds a lock 7 s in the test thread while another
# thread waits for it. Before, the report gave bare addresses (Nitro 11-24: the
# image's kernel had to be dug out to see ext2_flushd waiting on ext2_sync_all).
#
# Usage: ARCH=x86_64 bash tests/kmutexboot.sh   (after make ARCH=x86_64 initramfs build/ranix.elf)
set -u
cd "$(dirname "$0")/.."
B=build/kmutex
LOG=build/serial-kmutex.log
QEMU=${QEMU_CMD:-qemu-system-x86_64}
rm -rf "$B"; mkdir -p "$B/iso/boot/grub"
cp -a build/initramfs "$B/root"
printf '#!/bin/bash\necho KMUTEX-WAITING\nsleep 60\npoweroff -f\n' > "$B/root/test.sh"
(cd "$B/root" && find . -print0 | cpio --null -o -H newc --owner=0:0 > ../iso/boot/initramfs.cpio 2>/dev/null)
rm -rf "$B/root"
cp build/ranix.elf "$B/iso/boot/ranix.elf"
printf 'set timeout=0\nset default=0\nmenuentry "Ranix" {\n  multiboot2 /boot/ranix.elf ranix.wdtest=mutex\n  module2 /boot/initramfs.cpio\n}\n' > "$B/iso/boot/grub/grub.cfg"
grub-mkrescue -o "$B/kd.iso" "$B/iso" >/dev/null 2>&1
rm -f "$LOG"
timeout 120 $QEMU -smp 2 -m 1G -display none -no-reboot -serial file:"$LOG" -boot d -cdrom "$B/kd.iso" || true
rm -rf "$B"
grep -a -E "wdtest|mutex:" "$LOG" | head -4
if grep -aq "mutex: .* waited 5 s by pid [0-9]* (wdtest-waiter) at wdtest_mutex_waiter+0x[0-9a-f]*; held by pid [0-9]* (wdtest) state [0-9-]*, taken at test_thread+0x" "$LOG"; then
	echo "[kmutexboot] PASS: the wait report named both places"
	exit 0
fi
echo "[kmutexboot] FAIL"
exit 1
