#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# A CPU wedged with IRQs off is reported, not a silent freeze. ranix.wdtest=irqoff
# disables interrupts and spins; no timer interrupt runs there, so only the
# performance-counter NMI of the hard lockup detector can see it. It panics
# naming the CPU, with registers and stack, and -no-reboot ends QEMU. Before,
# the machine froze with nothing on the console (the Nitro freezes, 11-30).
# Needs a CPU model with a PMU (KVM -cpu host); without one the detector says
# 'off' at boot and the test reports SKIP.
#
# Usage: ARCH=x86_64 bash tests/nmiboot.sh   (after make ARCH=x86_64 initramfs build/ranix.elf)
set -u
cd "$(dirname "$0")/.."
B=build/nmiboot
LOG=build/serial-nmiboot.log
QEMU=${QEMU_CMD:-qemu-system-x86_64}
rm -rf "$B"; mkdir -p "$B/iso/boot/grub"
cp -a build/initramfs "$B/root"
printf '#!/bin/bash\necho NMIBOOT-WAITING\nsleep 60\npoweroff -f\n' > "$B/root/test.sh"   # the injection comes after boot
(cd "$B/root" && find . -print0 | cpio --null -o -H newc --owner=0:0 > ../iso/boot/initramfs.cpio 2>/dev/null)
rm -rf "$B/root"
cp build/ranix.elf "$B/iso/boot/ranix.elf"
printf 'set timeout=0\nset default=0\nmenuentry "Ranix" {\n  multiboot2 /boot/ranix.elf ranix.wdtest=irqoff\n  module2 /boot/initramfs.cpio\n}\n' > "$B/iso/boot/grub/grub.cfg"
grub-mkrescue -o "$B/nmi.iso" "$B/iso" >/dev/null 2>&1
rm -f "$LOG"
timeout 150 $QEMU -smp 2 -m 1G -display none -no-reboot -serial file:"$LOG" -boot d -cdrom "$B/nmi.iso" || true
rm -rf "$B"
grep -a -E "nmi_watchdog|wdtest|hard lockup|kernel panic" "$LOG" | head -5
if grep -aq "nmi_watchdog: off" "$LOG"; then echo "[nmiboot] SKIP: no performance counter"; exit 0; fi
if grep -aq "hard lockup: cpu" "$LOG" && grep -aq "kernel panic" "$LOG"; then
	echo "[nmiboot] PASS: the CPU spinning with IRQs off was reported"
	exit 0
fi
echo "[nmiboot] FAIL"
exit 1
