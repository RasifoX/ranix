#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# An NMI nobody claims does not end what it interrupts. Four user loops keep
# every CPU busy while QEMU's monitor sends 20 NMIs: all four must finish and
# the machine power off. Before, the first one that found the kernel panicked
# it and one that found a program killed that with SIGSEGV; a probe's NMI that
# a busy host delivered late did it to pid 1 (12-22).
#
# Usage: ARCH=x86_64 bash tests/nmistrayboot.sh   (after make ARCH=x86_64 initramfs build/ranix.elf)
set -u
cd "$(dirname "$0")/.."
B=build/nmistray
LOG=build/serial-nmistray.log
QEMU=${QEMU_CMD:-qemu-system-x86_64}
rm -rf "$B"; mkdir -p "$B/iso/boot/grub"
cp -a build/initramfs "$B/root"
cat > "$B/root/test.sh" <<'T'
#!/bin/bash
for _ in 1 2 3; do echo NMISTRAY-START; sleep 0.2; done   # a kernel line may land inside one
pids=
for i in 1 2 3 4; do (end=$((SECONDS + 10)); while [ $SECONDS -lt $end ]; do :; done) & pids="$pids $!"; done
n=0
for p in $pids; do wait $p && n=$((n + 1)); done
echo NMISTRAY-DONE $n   # one writer: four at once mixed their letters on the console
poweroff -f
T
(cd "$B/root" && find . -print0 | cpio --null -o -H newc --owner=0:0 > ../iso/boot/initramfs.cpio 2>/dev/null)
rm -rf "$B/root"
cp build/ranix.elf "$B/iso/boot/ranix.elf"
printf 'set timeout=0\nset default=0\nmenuentry "Ranix" {\n  multiboot2 /boot/ranix.elf panic=1\n  module2 /boot/initramfs.cpio\n}\n' > "$B/iso/boot/grub/grub.cfg"
grub-mkrescue -o "$B/nmi.iso" "$B/iso" >/dev/null 2>&1
rm -f "$LOG"
sent=0
timeout 150 $QEMU -smp 4 -m 1G -display none -no-reboot -serial file:"$LOG" -monitor unix:"$B/mon",server,nowait -boot d -cdrom "$B/nmi.iso" &
for _ in $(seq 1200); do grep -aqs "NMISTRAY-START" "$LOG" && break; sleep 0.1; done
python3 -I -c 'import socket, sys, time
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); time.sleep(1)
for _ in range(20):
    s.sendall(b"nmi\n"); time.sleep(0.2)' "$B/mon" && sent=1
wait
rm -rf "$B"
grep -a -E "^nmi:|\] nmi:|segfault|kernel panic" "$LOG" | head -5
[ $sent = 1 ] || echo "not all 20 NMIs went out"
if [ $sent = 1 ] && grep -aq "NMISTRAY-DONE 4" "$LOG" && ! grep -aq "kernel panic" "$LOG"; then
	echo "[nmistray] PASS: 20 stray NMIs, nothing died"
	exit 0
fi
echo "[nmistray] FAIL"
exit 1
