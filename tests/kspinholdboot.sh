#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# A spinlock held long by a CPU that waits on nothing is a wait, not a
# deadlock. ranix.wdtest=spinhold holds a lock 20 s with IRQs off on one CPU
# while the other spins for it, the shape a holder's vCPU has when the host
# does not run it. The waiter must note the wait, then get the lock; the
# machine must not panic. Before, the spin detector panicked "spinlock
# deadlock" at 10 s on time alone (12-20: two loaded TCG boots of 0.9.4 whose
# holders then let go).
#
# Usage: ARCH=x86_64 bash tests/kspinholdboot.sh   (after make ARCH=x86_64 initramfs build/ranix.elf)
set -u
cd "$(dirname "$0")/.."
B=build/kspinhold
LOG=build/serial-kspinhold.log
QEMU=${QEMU_CMD:-qemu-system-x86_64}
rm -rf "$B"; mkdir -p "$B/iso/boot/grub"
cp -a build/initramfs "$B/root"
printf '#!/bin/bash\necho KSPINHOLD-WAITING\nsleep 60\npoweroff -f\n' > "$B/root/test.sh"
(cd "$B/root" && find . -print0 | cpio --null -o -H newc --owner=0:0 > ../iso/boot/initramfs.cpio 2>/dev/null)
rm -rf "$B/root"
cp build/ranix.elf "$B/iso/boot/ranix.elf"
printf 'set timeout=0\nset default=0\nmenuentry "Ranix" {\n  multiboot2 /boot/ranix.elf ranix.wdtest=spinhold\n  module2 /boot/initramfs.cpio\n}\n' > "$B/iso/boot/grub/grub.cfg"
grub-mkrescue -o "$B/ks.iso" "$B/iso" >/dev/null 2>&1
rm -f "$LOG"
timeout 150 $QEMU -smp 2 -m 1G -display none -no-reboot -serial file:"$LOG" -boot d -cdrom "$B/ks.iso" || true
rm -rf "$B"
grep -a -E "wdog: test|smp: cpu|kernel panic" "$LOG" | head -6
if grep -aq "kernel panic" "$LOG"; then echo "[kspinholdboot] FAIL: panic"; exit 1; fi
# where names print as function+offset when the build carries its symbol table, else as addresses
if grep -aq "smp: cpu0 waiting [0-9]* ms for lock 0x[0-9a-f]* at [^;]*; cpu[0-9]* has it (taken at .*) and waits on no lock" "$LOG" &&
   grep -aq "smp: cpu0 got lock .* after [0-9]* ms" "$LOG" &&
   grep -aq "wdog: test spinhold waiter got the lock" "$LOG"; then
	echo "[kspinholdboot] PASS: the long hold was noted and the waiter got the lock"
	exit 0
fi
echo "[kspinholdboot] FAIL"
exit 1
