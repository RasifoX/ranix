#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# Three virtio disks, two virtio-net and two e1000 cards in one machine: every
# one is there under its own name and number, and all carry data at the same
# time (tests/multidev.py, in the guest). A driver that keeps its device in one
# static variable shows the first of them only. After the guest is off, the
# disk images must hold what it wrote: each its own.
#
# Usage: ARCH=x86_64 bash tests/multidevboot.sh   (after make ARCH=x86_64 initramfs build/ranix.elf)
set -u
cd "$(dirname "$0")/.."
B=build/multidevboot
LOG=build/serial-multidev.log
QEMU=${QEMU_CMD:-qemu-system-x86_64}
rm -rf "$B"; mkdir -p "$B/iso/boot/grub"
cp -a build/initramfs "$B/root"
cp tests/multidev.py "$B/root/multidev.py"
{
	echo '#!/bin/bash'
	echo 'PYTHONHOME=/usr PYTHONPATH=/usr/lib/python312.zip timeout 200 python3 /multidev.py 3 2>&1'
	echo 'echo MULTIDEV-END'
	echo 'poweroff -f'
} > "$B/root/test.sh"
chmod +x "$B/root/test.sh"
(cd "$B/root" && find . -print0 | cpio --null -o -H newc --owner=0:0 > ../iso/boot/initramfs.cpio 2>/dev/null)
rm -rf "$B/root"
cp build/ranix.elf "$B/iso/boot/ranix.elf"
printf 'set timeout=0\nset default=0\nmenuentry "Ranix" {\n  multiboot2 /boot/ranix.elf ranix.disk.rw=all\n  module2 /boot/initramfs.cpio\n}\n' > "$B/iso/boot/grub/grub.cfg"
grub-mkrescue -o "$B/md.iso" "$B/iso" >/dev/null 2>&1
truncate -s 8M "$B/a.img"; truncate -s 16M "$B/b.img" "$B/c.img"
DEVS=()
for i in a b c; do DEVS+=(-drive "file=$B/$i.img,if=virtio,format=raw"); done
n=0
for m in virtio-net-pci virtio-net-pci e1000 e1000; do
	DEVS+=(-netdev "user,id=n$n,net=10.77.$n.0/24,guestfwd=tcp:10.77.$n.100:7-cmd:cat" -device "$m,netdev=n$n,mac=52:54:00:00:77:0$n")
	n=$((n + 1))
done
rm -f "$LOG"
timeout 400 $QEMU -smp 2 -m 1G -display none -no-reboot -serial file:"$LOG" -boot d -cdrom "$B/md.iso" "${DEVS[@]}" || true
grep -a "^MULTIDEV" "$LOG" | tr -d '\r'
fail=0
grep -aq "^MULTIDEV-DONE PASS" "$LOG" || fail=1
# the guest wrote sha256("vdb 0") first on vdb, sha256("vdc 0") on vdc
for x in b c; do
	[ "$(head -c 32 "$B/$x.img" | od -An -tx1 | tr -d ' \n')" = "$(printf 'vd%s 0' $x | sha256sum | cut -d' ' -f1)" ] ||
		{ echo "[multidevboot] vd$x's image does not hold what was written to it"; fail=1; }
done
rm -rf "$B"
[ $fail = 0 ] && echo "[multidevboot] PASS" || echo "[multidevboot] FAIL"
exit $fail
