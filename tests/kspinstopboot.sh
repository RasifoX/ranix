#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# In a guest the holder of a spinlock can stand still because the host does not
# run its CPU, and that is no reason to panic, however long it takes. Part 1:
# ranix.wdtest=spinhold holds a lock with interrupts off on the last CPU, and the
# host stops that CPU for 70 s (vcpustop.py). The two that wait must say so, once
# between them, and get the lock when it runs again. Part 2: with spinwedge the
# holder runs and never lets go, and after a minute that must be a panic, told
# once. Before, part 1 was the same panic as part 2.
#
# Usage: ARCH=x86_64 bash tests/kspinstopboot.sh   (after make ARCH=x86_64 initramfs build/ranix.elf)
set -u
cd "$(dirname "$0")/.."
B=build/kspinstop
QEMU=${QEMU_CMD:-qemu-system-x86_64}

boot()   # HOOK SECONDS: a guest with 4 CPUs, its last one stopped that long; the log is $LOG
{
	LOG=build/serial-$1.log
	rm -rf "$B" "$LOG"; mkdir -p "$B/iso/boot/grub"
	cp -a build/initramfs "$B/root"
	printf '#!/bin/bash\nsleep 100\npoweroff -f\n' > "$B/root/test.sh"
	(cd "$B/root" && find . -print0 | cpio --null -o -H newc --owner=0:0 > ../iso/boot/initramfs.cpio 2>/dev/null)
	rm -rf "$B/root"
	cp build/ranix.elf "$B/iso/boot/ranix.elf"
	printf 'set timeout=0\nset default=0\nmenuentry "Ranix" {\n  multiboot2 /boot/ranix.elf panic=1 ranix.wdtest=%s\n  module2 /boot/initramfs.cpio\n}\n' "$1" > "$B/iso/boot/grub/grub.cfg"
	grub-mkrescue -o "$B/ks.iso" "$B/iso" >/dev/null 2>&1
	python3 tests/vcpustop.py "$LOG" "wdog: test injecting" 3 "$2" $QEMU -smp 4 -m 1G -display none -no-reboot \
		-serial file:"$LOG" -boot d -cdrom "$B/ks.iso"
	rm -rf "$B"
	grep -a -E "wdog: test|smp: cpu|kernel panic|  stop  " "$LOG" | cut -c1-250
}
count() { grep -ac "$1" "$LOG"; }
fail() { echo "[kspinstopboot] FAIL: $*"; exit 1; }

boot spinhold 70
[ "$(count "kernel panic")" = 0 ] || fail "a panic for a CPU the host did not run"
[ "$(count "waited [0-9]* ms for lock .*; the hypervisor is not running cpu3")" = 1 ] || fail "the wait was not told once"
[ "$(count "wdog: test spinhold waiter got the lock")" = 2 ] || fail "a waiter did not get the lock"
boot spinwedge 0
[ "$(count "smp: cpu[0-9] stuck [0-9]* ms on lock")" = 1 ] || fail "the wedge was not told once"
[ "$(count "stop    spinlock held too long")" = 1 ] || fail "no panic for a holder that runs and never lets go"
echo "[kspinstopboot] PASS: a holder the host stops is waited for, one that runs and never lets go is a panic"
