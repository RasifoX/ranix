#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# A free kernel heap chunk that links to itself stops the kernel with a report,
# it does not loop. userspace/test_heapselflink plants one (PR_RANIX_TEST_HOOK
# 32, a test_hooks kernel): the next allocation of its class must panic with
# "written after its free". Before, the free list walk went round for ever with
# interrupts off and the cross-CPU watchdog panicked naming nobody (Casper 12-20,
# LTP cachestat03).
#
# Usage: ARCH=x86_64 bash tests/heapselflinkboot.sh   (after make ARCH=x86_64 initramfs build/ranix.elf)
set -u
cd "$(dirname "$0")/.."
B=build/heapselflink
LOG=build/serial-heapselflink.log
QEMU=${QEMU_CMD:-qemu-system-x86_64}
rm -rf "$B"; mkdir -p "$B/iso/boot/grub"
# the test alone is init: the full initramfs (about 1 GB) does not fit the VM
mkdir -p "$B/root/dev" "$B/root/proc"
cp build/initramfs/bin/test_heapselflink "$B/root/init"
(cd "$B/root" && find . -print0 | cpio --null -o -H newc --owner=0:0 > ../iso/boot/initramfs.cpio 2>/dev/null)
rm -rf "$B/root"
cp build/ranix.elf "$B/iso/boot/ranix.elf"
printf 'set timeout=0\nset default=0\nmenuentry "Ranix" {\n  multiboot2 /boot/ranix.elf ranix.test_hooks panic=1\n  module2 /boot/initramfs.cpio\n}\n' > "$B/iso/boot/grub/grub.cfg"
grub-mkrescue -o "$B/df.iso" "$B/iso" >/dev/null 2>&1
rm -f "$LOG"
timeout 300 $QEMU -smp 2 -m 1G -display none -no-reboot -serial file:"$LOG" -boot d -cdrom "$B/df.iso" || true
rm -rf "$B"
grep -a -E "planting|links to|written after|FAIL|stop " "$LOG" | head -5
if grep -aq "planting" "$LOG" && grep -aq "written after its free" "$LOG" && ! grep -aq "FAIL the kernel went on" "$LOG"; then
	echo "[heapselflinkboot] PASS: the self-linked chunk stopped the kernel with a report"
	exit 0
fi
echo "[heapselflinkboot] FAIL"
exit 1
