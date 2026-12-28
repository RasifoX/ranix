#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# The first program ends: the panic screen shows how, and the last lines of the
# console and of the kernel log, which it covers (a missing library said there).
#
# Usage: bash tests/initexitboot.sh   (after make ARCH=x86_64 build/ranix.elf)
set -u
cd "$(dirname "$0")/.."
B=build/initexit.$$
LOG=build/serial-initexit.log
QEMU=${QEMU_CMD:-qemu-system-x86_64}
bad=0
want() { tr -d '\r' < "$LOG" | sed -n '/RANIX kernel panic/,$p' | grep -aqE -- "$1" || { echo "[initexitboot] missing: $1"; bad=1; }; }
boot()
{
	rm -rf "$B" "$LOG"; mkdir -p "$B/iso/boot/grub" "$B/root/dev" "$B/root/proc"
	${CC_USER:-musl-gcc} -static -O2 -o "$B/root/init" userspace/initexit_init.c || exit 1
	[ "$1" = signal ] && : > "$B/root/signal"
	(cd "$B/root" && find . -print0 | cpio --null -o -H newc --owner=0:0 > ../iso/boot/initramfs.cpio 2>/dev/null)
	cp "${KERNEL:-build/ranix.elf}" "$B/iso/boot/ranix.elf"
	printf 'set timeout=0\nmenuentry "Ranix" {\n  multiboot2 /boot/ranix.elf panic=1\n  module2 /boot/initramfs.cpio\n}\n' > "$B/iso/boot/grub/grub.cfg"
	grub-mkrescue -o "$B/p.iso" "$B/iso" >/dev/null 2>&1
	timeout 120 $QEMU ${QEMU_CPU:--enable-kvm -cpu host} -smp 2 -m 512M -display none -no-reboot -nic none -serial file:"$LOG" -boot d -cdrom "$B/p.iso" || true
	rm -rf "$B"
}
boot exit
want '^  stop    Attempted to kill init! exitcode=0x00007f00'
want '^  init    init exited with status 127: usually a program or library that is missing$'
want '^    INITEXIT: cannot open libmissing.so.1$'
want '^    INITEXIT: a line without its end$'
want "^  log     the kernel's last lines:"
want 'end of panic'
tr -d '\r' < "$LOG" | sed -n '/RANIX kernel panic/,$p' | grep -aq 'too old' && { echo "[initexitboot] more lines than asked for"; bad=1; }
boot signal
want '^  init    init was ended by signal 11'
want '^    INITEXIT: cannot open libmissing.so.1$'
[ $bad = 0 ] && echo "[initexitboot] PASS" || echo "[initexitboot] FAIL"
exit $bad
