#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# An interrupt does not land on a deep task stack. ranix.wdtest=irqdeep fills a
# kernel thread's stack to within about 1 KB of its guard page (room for an
# interrupt's saved frame, not for its handler too) and waits out four
# timer ticks with interrupts on. x86_64 runs a kernel-mode interrupt's handler
# on the CPU's IRQ stack: the thread survives. Before, the handler ran on the
# task's stack, and the timer's frames on top ran it into the guard page (the
# c-umountbusy overflow of 11-26/27, a disk mount under a timer interrupt).
#
# Usage: ARCH=x86_64 bash tests/irqdeepboot.sh   (after make ARCH=x86_64 initramfs build/ranix.elf)
set -u
cd "$(dirname "$0")/.."
B=build/irqdeep
LOG=build/serial-irqdeep.log
QEMU=${QEMU_CMD:-qemu-system-x86_64}
rm -rf "$B"; mkdir -p "$B/iso/boot/grub"
cp -a build/initramfs "$B/root"
printf '#!/bin/bash\necho IRQDEEP-WAITING\nsleep 60\npoweroff -f\n' > "$B/root/test.sh"
(cd "$B/root" && find . -print0 | cpio --null -o -H newc --owner=0:0 > ../iso/boot/initramfs.cpio 2>/dev/null)
rm -rf "$B/root"
cp build/ranix.elf "$B/iso/boot/ranix.elf"
printf 'set timeout=0\nset default=0\nmenuentry "Ranix" {\n  multiboot2 /boot/ranix.elf ranix.wdtest=irqdeep\n  module2 /boot/initramfs.cpio\n}\n' > "$B/iso/boot/grub/grub.cfg"
grub-mkrescue -o "$B/kd.iso" "$B/iso" >/dev/null 2>&1
rm -f "$LOG"
timeout 120 $QEMU -smp 2 -m 1G -display none -no-reboot -serial file:"$LOG" -boot d -cdrom "$B/kd.iso" || true
rm -rf "$B"
grep -a -E "wdtest|irqdeep|stack overflow|stop " "$LOG" | head -4
if grep -aq "wdog: test irqdeep survived 4 timer ticks" "$LOG" && ! grep -aq "kernel stack overflow" "$LOG"; then
	echo "[irqdeepboot] PASS: the timer interrupts ran off the task's stack"
	exit 0
fi
echo "[irqdeepboot] FAIL"
exit 1
