#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# The local APIC in x2APIC mode. On a CPU that offers it (here QEMU TCG with
# -cpu max) Ranix uses the MSR interface, as Linux does: every CPU must come up
# (INIT/SIPI through the 64-bit ICR), the timers tick, and IPIs work (a TLB
# shootdown stress and an FPU-across-CPUs test). With ranix.nox2apic the same
# boot uses the MMIO page. Before, the MMIO page was all there was, which a
# firmware that hands over in x2APIC mode leaves dead.
#
# Usage: ARCH=x86_64 bash tests/x2apicboot.sh   (after make ARCH=x86_64 initramfs build/ranix.elf)
set -u
cd "$(dirname "$0")/.."
B=build/x2apicboot
QEMU=qemu-system-x86_64
fail=0
for mode in x2apic nox2apic; do
	LOG=build/serial-x2apic-$mode.log
	rm -rf "$B"; mkdir -p "$B/iso/boot/grub"
	cp -a build/initramfs "$B/root"
	printf '#!/bin/sh\ndmesg | grep -E "apic: |smp: [0-9]"\n/bin/test_tlbshoot 2>&1 | tail -1 | sed "s/^/TLBSHOOT /"\n/bin/test_fpusmp 2>&1 | tail -1 | sed "s/^/FPUSMP /"\npoweroff -f\n' > "$B/root/etc/rcinit.sh"
	chmod +x "$B/root/etc/rcinit.sh"
	(cd "$B/root" && find . -print0 | cpio --null -o -H newc --owner=0:0 > ../iso/boot/initramfs.cpio 2>/dev/null)
	rm -rf "$B/root"
	cp build/ranix.elf "$B/iso/boot/ranix.elf"
	extra=""; [ $mode = nox2apic ] && extra=" ranix.nox2apic"
	printf 'set timeout=0\nset default=0\nmenuentry "Ranix" {\n  multiboot2 /boot/ranix.elf init=/etc/rcinit.sh%s\n  module2 /boot/initramfs.cpio\n}\n' "$extra" > "$B/iso/boot/grub/grub.cfg"
	grub-mkrescue -o "$B/kd.iso" "$B/iso" >/dev/null 2>&1
	rm -f "$LOG"
	timeout 600 $QEMU -accel tcg -cpu max -smp 4 -m 1G -display none -no-reboot -serial file:"$LOG" -boot d -cdrom "$B/kd.iso" 2>/dev/null || true
	rm -rf "$B"
	want="apic: x2APIC"; [ $mode = nox2apic ] && want="apic: xAPIC (nox2apic)"
	grep -a -E "apic: |smp: [0-9]|TLBSHOOT|FPUSMP|panic|PANIC" "$LOG" | head -8 | sed "s/^/[$mode] /"
	if grep -aq "$want" "$LOG" && grep -aq "smp: 4/4 cpus online" "$LOG" &&
	   grep -aq "^TLBSHOOT OK" "$LOG" && grep -aq "^FPUSMP OK" "$LOG"; then
		echo "[x2apicboot] $mode: PASS"
	else
		echo "[x2apicboot] $mode: FAIL"; fail=1
	fi
done
[ $fail = 0 ] && echo "[x2apicboot] PASS" || echo "[x2apicboot] FAIL"
exit $fail
