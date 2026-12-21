#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# A serial line whose far end stops reading for a while loses what did not fit,
# not the console. The serial port is a QEMU socket; the reader here connects
# and reads nothing for 100 s while the guest writes 400 KB to its console
# (the socket fills: QEMU then holds THR until the reader reads), and at 70 s a
# kernel message (polled: it finds the transmitter full and gives up on it).
# Then the reader drains the line, and a kernel message the guest logs at
# 110 s must arrive. Before, the first such wait marked the UART absent for
# good: the 0.9.4 try ISO under OVMF printed half a line, then nothing for 7 min.
#
# Usage: ARCH=x86_64 bash tests/serialstallboot.sh   (after make ARCH=x86_64 initramfs build/ranix.elf)
set -u
cd "$(dirname "$0")/.."
B=build/serialstall
LOG=build/serial-serialstall.log
QEMU=${QEMU_CMD:-qemu-system-x86_64}
rm -rf "$B"; mkdir -p "$B/iso/boot/grub"
cp -a build/initramfs "$B/root"
cat > "$B/root/test.sh" <<'T'
#!/bin/bash
sleep 2
head -c 400000 /dev/zero | tr '\0' 'x' > /dev/console &
sleep 68
echo "<3>SERIALSTALL-DURING" > /dev/kmsg
sleep 40
echo "<3>SERIALSTALL-LATE" > /dev/kmsg
sleep 3
poweroff -f
T
chmod +x "$B/root/test.sh"
(cd "$B/root" && find . -print0 | cpio --null -o -H newc --owner=0:0 > ../iso/boot/initramfs.cpio 2>/dev/null)
rm -rf "$B/root"
cp build/ranix.elf "$B/iso/boot/ranix.elf"
printf 'set timeout=0\nset default=0\nmenuentry "Ranix" {\n  multiboot2 /boot/ranix.elf\n  module2 /boot/initramfs.cpio\n}\n' > "$B/iso/boot/grub/grub.cfg"
grub-mkrescue -o "$B/ss.iso" "$B/iso" >/dev/null 2>&1
rm -f "$LOG"
timeout 330 $QEMU -smp 2 -m 1G -display none -no-reboot -boot d -cdrom "$B/ss.iso" \
	-chardev socket,id=s0,path="$B/sock",server=on,wait=off -serial chardev:s0 &
q=$!
python3 - "$B/sock" "$LOG" <<'P'
import socket, sys, time
s = socket.socket(socket.AF_UNIX)
for _ in range(100):
    try: s.connect(sys.argv[1]); break
    except OSError: time.sleep(0.2)
time.sleep(100)                     # the far end reads nothing for a while
s.settimeout(1); out = b""; end = time.time() + 200
while time.time() < end and b"SERIALSTALL-LATE" not in out:
    try:
        d = s.recv(65536)
        if not d: break
        out += d
    except socket.timeout: pass
open(sys.argv[2], "wb").write(out)
P
wait $q
rm -rf "$B"
echo "received $(wc -c < "$LOG") bytes"; grep -a -o "SERIALSTALL-[A-Z]*\|kernel panic" "$LOG" | sort | uniq -c
if grep -aq "SERIALSTALL-LATE" "$LOG"; then
	echo "[serialstallboot] PASS: the console came back after the line stalled"
	exit 0
fi
echo "[serialstallboot] FAIL: nothing from the kernel after the stall"
exit 1
