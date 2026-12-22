#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# A panic stops every other CPU: with three busy threads on the other
# CPUs, sysrq 'c' panics the kernel and the report must say "cpus    3 of 3
# others stopped" and reach its end, although two of them write to the screen
# all the time and can stop with its lock held. Before, the other CPUs ran on
# under a "state frozen" screen. Then once more with the last CPU stopped by the
# host (vcpustop.py) before the panic: it cannot answer, and the report must still
# reach its end. Before, the first lock a stopped CPU held was waited for for ever.
#
# Usage: bash tests/panicstopboot.sh   (after make ARCH=x86_64 build/ranix.elf)
set -u
cd "$(dirname "$0")/.."
B=build/panicstop
LOG=build/serial-panicstop.log
QEMU=${QEMU_CMD:-qemu-system-x86_64}

boot()   # LATE: 1 for the round with a CPU the host has stopped
{
	rm -rf "$B" "$LOG"; mkdir -p "$B/iso/boot/grub" "$B/root/dev" "$B/root/proc"
	${CC_USER:-musl-gcc} -static -O2 -pthread -o "$B/root/init" userspace/panicstop_init.c || exit 1
	[ "$1" = 1 ] && : > "$B/root/late"
	(cd "$B/root" && find . -print0 | cpio --null -o -H newc --owner=0:0 > ../iso/boot/initramfs.cpio 2>/dev/null)
	cp build/ranix.elf "$B/iso/boot/ranix.elf"
	printf 'set timeout=0\nmenuentry "Ranix" {\n  multiboot2 /boot/ranix.elf panic=1\n  module2 /boot/initramfs.cpio\n}\n' > "$B/iso/boot/grub/grub.cfg"
	grub-mkrescue -o "$B/p.iso" "$B/iso" >/dev/null 2>&1
	timeout ${PANICSTOP_TIMEOUT:-240} python3 tests/vcpustop.py "$LOG" "PANICSTOP: screen" 3 $(($1 * 60)) \
		$QEMU ${QEMU_CPU:--accel tcg,thread=multi -cpu max} -smp 4 -m 1G -display none -no-reboot -serial file:"$LOG" -boot d -cdrom "$B/p.iso" || true
	rm -rf "$B"
	tr -d '\r' < "$LOG" | grep -a -E "PANICSTOP|RANIX kernel panic|  cpus " | head -5
}
says() { tr -d '\r' < "$LOG" | grep -aq "$1"; }
fail() { echo "[panicstopboot] FAIL: $*"; exit 1; }

boot 0
says "  cpus    3 of 3 others stopped" || fail "a CPU ran on"
says "end of panic" || fail "the report has no end"
boot 1
says "RANIX kernel panic" || fail "with a CPU the host has stopped there is no report"
says "  cpus    2 of 3 others stopped" || fail "the host's stop did not come before the panic"
says "end of panic" || fail "with a CPU the host has stopped the report has no end"
echo "[panicstopboot] PASS: the panic stopped the other CPUs and told its report"
