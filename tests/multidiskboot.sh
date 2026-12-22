#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# Three SATA disks on two AHCI controllers and three NVMe namespaces on two
# NVMe controllers in one machine (tests/multidisk.py, in the guest): each is
# there under Linux's name and place, and all carry data at the same time.
# After the guest is off, every image must hold what was written to that disk.
#
# Usage: ARCH=x86_64 bash tests/multidiskboot.sh   (after make ARCH=x86_64 initramfs build/ranix.elf)
set -u
cd "$(dirname "$0")/.."
B=build/multidiskboot
LOG=build/serial-multidisk.log
QEMU=${QEMU_CMD:-qemu-system-x86_64}
rm -rf "$B"; mkdir -p "$B/iso/boot/grub"
cp -a build/initramfs "$B/root"
cp tests/multidisk.py "$B/root/multidisk.py"
{
	echo '#!/bin/bash'
	echo 'PYTHONHOME=/usr PYTHONPATH=/usr/lib/python312.zip timeout 200 python3 /multidisk.py 2>&1'
	echo 'poweroff -f'
} > "$B/root/test.sh"
chmod +x "$B/root/test.sh"
(cd "$B/root" && find . -print0 | cpio --null -o -H newc --owner=0:0 > ../iso/boot/initramfs.cpio 2>/dev/null)
rm -rf "$B/root"
cp build/ranix.elf "$B/iso/boot/ranix.elf"
printf 'set timeout=0\nset default=0\nmenuentry "Ranix" {\n  multiboot2 /boot/ranix.elf ranix.disk.rw=all\n  module2 /boot/initramfs.cpio\n}\n' > "$B/iso/boot/grub/grub.cfg"
grub-mkrescue -o "$B/md.iso" "$B/iso" >/dev/null 2>&1
DEVS=(-device ich9-ahci,id=a0,addr=0x10 -device ich9-ahci,id=a1,addr=0x11
      -device nvme,id=c0,serial=bfnvme0,addr=0x12 -device nvme,id=c1,serial=bfnvme1,addr=0x13)
NAMES=(sda sdb sdc nvme0n1 nvme1n1 nvme1n2)
ON=(ide-hd,bus=a0.1,serial=bfsata1 ide-hd,bus=a0.4,serial=bfsata4 ide-hd,bus=a1.0,serial=bfsata0
    nvme-ns,bus=c0,nsid=1 nvme-ns,bus=c1,nsid=1 nvme-ns,bus=c1,nsid=2)
for i in "${!NAMES[@]}"; do
	truncate -s $((20 + i))M "$B/d$i.img"
	DEVS+=(-drive "id=d$i,file=$B/d$i.img,if=none,format=raw" -device "${ON[$i]},drive=d$i")
done
rm -f "$LOG"
timeout 400 $QEMU -smp 2 -m 1G -display none -no-reboot -serial file:"$LOG" -boot d -cdrom "$B/md.iso" "${DEVS[@]}" || true
grep -a "^MULTIDISK" "$LOG" | tr -d '\r'
fail=0
grep -aq "^MULTIDISK-DONE PASS" "$LOG" || fail=1
for i in "${!NAMES[@]}"; do      # each disk begins with sha256("<name> 0")
	[ "$(head -c 32 "$B/d$i.img" | od -An -tx1 | tr -d ' \n')" = "$(printf '%s 0' "${NAMES[$i]}" | sha256sum | cut -d' ' -f1)" ] ||
		{ echo "[multidiskboot] ${NAMES[$i]}'s image does not hold what was written to it"; fail=1; }
done
rm -rf "$B"
[ $fail = 0 ] && echo "[multidiskboot] PASS" || echo "[multidiskboot] FAIL"
exit $fail
