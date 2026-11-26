#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# A double fault is reported, not a silent reset. ranix.wdtest=stack points the
# stack at an unmapped page and pushes: the page fault cannot push its frame,
# the CPU raises #DF. That runs on its own IST stack and panics, naming the
# double fault on the serial console. Before, #DF pushed onto the same broken
# stack, faulted again, and the triple fault reset the machine with nothing on
# the console or in pstore (Casper, 11-26 01:05).
#
# Usage: ARCH=x86_64 bash tests/dfboot.sh   (after make ARCH=x86_64 initramfs build/ranix.elf)
set -u
cd "$(dirname "$0")/.."
B=build/dfboot
LOG=build/serial-dfboot.log
QEMU=${QEMU_CMD:-qemu-system-x86_64}
rm -rf "$B"; mkdir -p "$B/iso/boot/grub"
cp -a build/initramfs "$B/root"
printf '#!/bin/bash\necho DFBOOT-WAITING\nsleep 60\npoweroff -f\n' > "$B/root/test.sh"   # the injection comes after boot
(cd "$B/root" && find . -print0 | cpio --null -o -H newc --owner=0:0 > ../iso/boot/initramfs.cpio 2>/dev/null)
rm -rf "$B/root"
cp build/ranix.elf "$B/iso/boot/ranix.elf"
printf 'set timeout=0\nset default=0\nmenuentry "Ranix" {\n  multiboot2 /boot/ranix.elf ranix.wdtest=stack\n  module2 /boot/initramfs.cpio\n}\n' > "$B/iso/boot/grub/grub.cfg"
grub-mkrescue -o "$B/df.iso" "$B/iso" >/dev/null 2>&1
rm -f "$LOG"
timeout 120 $QEMU -smp 2 -m 1G -display none -no-reboot -serial file:"$LOG" -boot d -cdrom "$B/df.iso" || true
rm -rf "$B"
grep -a -E "wdtest|double fault|stop " "$LOG" | head -4
if grep -aq "wdog: test injecting stack" "$LOG" && grep -aq "double fault" "$LOG" && grep -aq "kernel panic" "$LOG"; then
	echo "[dfboot] PASS: the double fault panicked on its own stack"
	exit 0
fi
echo "[dfboot] FAIL"
exit 1
