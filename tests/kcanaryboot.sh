#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# A broken stack canary names what broke it. ranix.wdtest=canary writes a
# return address over the base of a kernel thread's stack, as a call chain
# running off the stack would, and runs the check: the panic must print the
# lowest words of the stack with that address named (test_thread). Before, the
# panic said only "kstack overflow detected" (a Ranix guest on Casper, 11-26,
# test_umountbusy), with nothing to tell a deep call chain from a stray write.
#
# Usage: ARCH=x86_64 bash tests/kcanary.sh   (after make ARCH=x86_64 initramfs build/ranix.elf)
set -u
cd "$(dirname "$0")/.."
B=build/kcanary
LOG=build/serial-kcanary.log
QEMU=${QEMU_CMD:-qemu-system-x86_64}
rm -rf "$B"; mkdir -p "$B/iso/boot/grub"
cp -a build/initramfs "$B/root"
printf '#!/bin/bash\necho KCANARY-WAITING\nsleep 60\npoweroff -f\n' > "$B/root/test.sh"   # the injection comes after boot
(cd "$B/root" && find . -print0 | cpio --null -o -H newc --owner=0:0 > ../iso/boot/initramfs.cpio 2>/dev/null)
rm -rf "$B/root"
cp build/ranix.elf "$B/iso/boot/ranix.elf"
printf 'set timeout=0\nset default=0\nmenuentry "Ranix" {\n  multiboot2 /boot/ranix.elf ranix.wdtest=canary\n  module2 /boot/initramfs.cpio\n}\n' > "$B/iso/boot/grub/grub.cfg"
grub-mkrescue -o "$B/df.iso" "$B/iso" >/dev/null 2>&1
rm -f "$LOG"
timeout 120 $QEMU -smp 2 -m 1G -display none -no-reboot -serial file:"$LOG" -boot d -cdrom "$B/df.iso" || true
rm -rf "$B"
grep -a -E "wdtest|canary gone|test_thread|stop " "$LOG" | head -5
if grep -aq "wdog: test injecting canary" "$LOG" && grep -aq "canary gone" "$LOG" &&
   grep -aq "+  0 .* test_thread+0x8" "$LOG" && grep -aq "kstack overflow detected" "$LOG"; then
	echo "[kcanaryboot] PASS: the panic named the return address over the canary"
	exit 0
fi
echo "[kcanaryboot] FAIL"
exit 1
