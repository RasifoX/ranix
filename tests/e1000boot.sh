#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# Ranix on QEMU's default PC network card, the Intel 82540EM (e1000). The suite
# itself runs on virtio-net, so without this nothing boots the e1000 driver,
# and it is the card someone gets who runs a Ranix ISO without naming one.
# Checks: the driver claims the card, the link comes up, DHCP and SLAAC
# configure eth0 (both answered by slirp, no internet needed), and 4 MiB sent
# to slirp's TCP echo at 10.0.2.100:7 come back byte for byte (multi-frame
# receive and transmit through both rings, several laps of each).
#
# Usage: ARCH=x86_64 bash tests/e1000boot.sh   (after make ARCH=x86_64 initramfs build/ranix.elf)
set -u
cd "$(dirname "$0")/.."
B=build/e1000boot
LOG=build/serial-e1000.log
QEMU=${QEMU_CMD:-qemu-system-x86_64}
rm -rf "$B"; mkdir -p "$B/iso/boot/grub"
cp -a build/initramfs "$B/root"
cat > "$B/root/echo4m.py" <<'EOF'
import socket, threading, hashlib
N = 4 << 20
data = bytes((i * 1103515245 + 12345) >> 16 & 0xFF for i in range(65536)) * (N // 65536)
s = socket.create_connection(("10.0.2.100", 7), timeout=60)
got = bytearray()
def rd():
    while len(got) < N:
        b = s.recv(65536)
        if not b:
            break
        got.extend(b)
t = threading.Thread(target=rd)
t.start()
s.sendall(data)
t.join(120)
ok = bytes(got) == data
print("E1K echo: %s %d/%d %s" % ("OK" if ok else "FAIL", len(got), N, hashlib.sha256(got).hexdigest()[:16]))
EOF
{
	echo '#!/bin/bash'
	echo 'echo E1K-BOOTED'
	echo 'for i in $(seq 1 30); do ip addr show eth0 2>/dev/null | grep -q "inet 10.0.2.15/" && break; sleep 1; done'
	echo 'echo "E1K v4: $(ip addr show eth0 | grep -o "inet 10.0.2.15/24")"'
	echo 'for i in $(seq 1 15); do ip addr show eth0 | grep -q "inet6 .*scope global" && break; sleep 1; done'
	echo 'echo "E1K v6: $(ip addr show eth0 | grep -c "inet6 .*scope global")"'
	echo 'PYTHONHOME=/usr PYTHONPATH=/usr/lib/python312.zip timeout 200 python3 /echo4m.py 2>&1 | tail -1'
	echo 'echo E1K-DONE'
	echo 'poweroff -f'
} > "$B/root/test.sh"
chmod +x "$B/root/test.sh"
(cd "$B/root" && find . -print0 | cpio --null -o -H newc --owner=0:0 > ../iso/boot/initramfs.cpio 2>/dev/null)
rm -rf "$B/root"
cp build/ranix.elf "$B/iso/boot/ranix.elf"
printf 'set timeout=0\nset default=0\nmenuentry "Ranix" {\n  multiboot2 /boot/ranix.elf\n  module2 /boot/initramfs.cpio\n}\n' > "$B/iso/boot/grub/grub.cfg"
grub-mkrescue -o "$B/e1k.iso" "$B/iso" >/dev/null 2>&1
rm -f "$LOG"
timeout 600 $QEMU -smp 2 -m 1G -display none -no-reboot -serial file:"$LOG" -boot d -cdrom "$B/e1k.iso" \
	-netdev user,id=n0,guestfwd=tcp:10.0.2.100:7-cmd:cat -device e1000,netdev=n0 || true
rm -rf "$B"
grep -a -E "E1K|e1000:" "$LOG" | head -12
fail=0
grep -aq "e1000: 8086:100e" "$LOG"           || { echo "[e1000boot] driver did not claim the card"; fail=1; }
grep -aq "e1000: link 1000 Mb/s full" "$LOG" || { echo "[e1000boot] no link"; fail=1; }
grep -aq "E1K v4: inet 10.0.2.15/24" "$LOG"  || { echo "[e1000boot] no DHCP address"; fail=1; }
grep -aq "E1K v6: [1-9]" "$LOG"              || { echo "[e1000boot] no SLAAC address"; fail=1; }
grep -aq "E1K echo: OK" "$LOG"               || { echo "[e1000boot] TCP echo failed"; fail=1; }
grep -aq "E1K-DONE" "$LOG"                   || { echo "[e1000boot] did not finish"; fail=1; }
[ $fail = 0 ] && echo "[e1000boot] PASS" || echo "[e1000boot] FAIL"
exit $fail
