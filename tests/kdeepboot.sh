#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# A kernel stack overflow stops at the guard page and is named. ranix.wdtest=deep
# runs a call chain of 512-byte frames until it leaves its kernel thread's
# stack. x86_64 stacks live in a window with an unmapped page below each
# (arch/x86_64/kstack.c): the push faults there, the fault cannot push its own
# frame, and the double fault (on its IST stack) must panic naming the stack
# overflow and the thread. Before, stacks were bare direct-map pages: the chain
# wrote over whatever lay below, silently, until something else broke.
#
# Usage: ARCH=x86_64 bash tests/kdeepboot.sh   (after make ARCH=x86_64 initramfs build/ranix.elf)
set -u
cd "$(dirname "$0")/.."
B=build/kdeep
LOG=build/serial-kdeep.log
QEMU=${QEMU_CMD:-qemu-system-x86_64}
rm -rf "$B"; mkdir -p "$B/iso/boot/grub"
cp -a build/initramfs "$B/root"
printf '#!/bin/bash\necho KDEEP-WAITING\nsleep 60\npoweroff -f\n' > "$B/root/test.sh"
(cd "$B/root" && find . -print0 | cpio --null -o -H newc --owner=0:0 > ../iso/boot/initramfs.cpio 2>/dev/null)
rm -rf "$B/root"
cp build/ranix.elf "$B/iso/boot/ranix.elf"
printf 'set timeout=0\nset default=0\nmenuentry "Ranix" {\n  multiboot2 /boot/ranix.elf ranix.wdtest=deep\n  module2 /boot/initramfs.cpio\n}\n' > "$B/iso/boot/grub/grub.cfg"
grub-mkrescue -o "$B/kd.iso" "$B/iso" >/dev/null 2>&1
rm -f "$LOG"
timeout 120 $QEMU -smp 2 -m 1G -display none -no-reboot -serial file:"$LOG" -boot d -cdrom "$B/kd.iso" || true
rm -rf "$B"
grep -a -E "wdtest|stack overflow|stop " "$LOG" | head -4
# and the call trace that ran off the stack: the overflow's sp is in the guard,
# so the screen must not read there (it used to fault and stop before the trace)
if grep -aq "wdog: test injecting deep" "$LOG" && grep -aq "kernel stack overflow: a push at .* pid [0-9]* (wdtest)" "$LOG" &&
   [ "$(sed -n '/call trace/,$p' "$LOG" | grep -ac 'wdtest_deep+')" -ge 3 ]; then
	echo "[kdeepboot] PASS: the overflow hit the guard page and was named"
	exit 0
fi
echo "[kdeepboot] FAIL"
exit 1
