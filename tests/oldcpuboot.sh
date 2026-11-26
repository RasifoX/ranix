#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# Ranix on an old x86_64 CPU. Every optional instruction the kernel uses
# (RDRAND/RDSEED, XSAVE/AVX, CLFLUSHOPT, MONITOR/MWAIT, SMEP, PCID, 1 GB pages,
# NX) must be asked of CPUID first; one that is not faults with #UD or a
# reserved-bit page fault the first time it runs, and modern test machines
# (Casper, KVM -cpu host) never show it. QEMU's TCG emulates exactly what a
# CPU model has, so boot under a 2008 Core 2 (Penryn: no AVX, no XSAVE, no
# RDRAND, no SMEP) with NX and 1 GB pages also taken away, and run a few
# userspace tests that touch the FPU, entropy, memory and threads.
#
# Usage: ARCH=x86_64 bash tests/oldcpuboot.sh   (after make ARCH=x86_64 initramfs build/ranix.elf)
#        OLDCPU=qemu64 bash tests/oldcpuboot.sh  (another CPU model)
set -u
cd "$(dirname "$0")/.."
CPU=${OLDCPU:-Penryn,-nx,-pdpe1gb}
B=build/oldcpu
LOG=build/serial-oldcpu.log
QEMU=${QEMU_CMD:-qemu-system-x86_64}
TESTS="test_getrandom test_mmap test_pipedata test_cloneflags test_fpusmp test_avx"
rm -rf "$B"; mkdir -p "$B/iso/boot/grub"
cp -a build/initramfs "$B/root"
{
	echo '#!/bin/bash'
	echo 'echo OLDCPU-BOOTED'
	for t in $TESTS; do echo "echo \"OLDCPU $t: \$(timeout 300 /bin/$t 2>&1 | tail -1 | cut -c1-60)\""; done
	echo 'echo OLDCPU-DONE'
	echo 'poweroff -f'
} > "$B/root/test.sh"
(cd "$B/root" && find . -print0 | cpio --null -o -H newc --owner=0:0 > ../iso/boot/initramfs.cpio 2>/dev/null)
rm -rf "$B/root"
cp build/ranix.elf "$B/iso/boot/ranix.elf"
printf 'set timeout=0\nset default=0\nmenuentry "Ranix" {\n  multiboot2 /boot/ranix.elf\n  module2 /boot/initramfs.cpio\n}\n' > "$B/iso/boot/grub/grub.cfg"
grub-mkrescue -o "$B/old.iso" "$B/iso" >/dev/null 2>&1
rm -f "$LOG"
timeout 900 $QEMU -accel tcg -cpu "$CPU" -smp 2 -m 1G -display none -no-reboot -serial file:"$LOG" -boot d -cdrom "$B/old.iso" || true
rm -rf "$B"
grep -a -E "OLDCPU|stop |invalid opcode|#UD" "$LOG" | head -12
fail=0
grep -aq "OLDCPU-DONE" "$LOG" || fail=1
for t in $TESTS; do
	r=$(grep -a "OLDCPU $t: " "$LOG" | head -1 | sed "s/.*OLDCPU $t: //")
	case "$r" in OK*|SKIP*) ;; *) echo "[oldcpuboot] $t: '$r'"; fail=1 ;; esac
done
if [ $fail = 0 ]; then echo "[oldcpuboot] PASS ($CPU)"; exit 0; fi
echo "[oldcpuboot] FAIL ($CPU)"
exit 1
