#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# What fsync promises must reach the device. Disks with a write cache (virtio,
# SATA, USB and NVMe with ext4, one with FAT): every fsync-like call in the guest
# (tests/blockflush.py) is counted at QEMU's drives (tests/blockflushhost.py).
# Then a second boot with a USB disk that refuses every flush: only its own
# fsync may fail, the other disk's filesystem goes on.
#
# Usage: ARCH=x86_64 bash tests/blockflushboot.sh   (after make ARCH=x86_64 initramfs build/ranix.elf)
set -u
cd "$(dirname "$0")/.."
B=build/blockflushboot
QEMU=${QEMU_CMD:-qemu-system-x86_64}
MKFS=$(PATH=$PATH:/sbin:/usr/sbin command -v mkfs.ext4) && DEBUGFS=$(PATH=$PATH:/sbin:/usr/sbin command -v debugfs) &&
	MKFAT=$(PATH=$PATH:/sbin:/usr/sbin command -v mkfs.vfat) || { echo "[blockflushboot] needs e2fsprogs and dosfstools"; exit 2; }
fail=0
boot_iso() {   # $1: blockflush.py's argument
	rm -rf "$B"; mkdir -p "$B/iso/boot/grub"
	cp -a build/initramfs "$B/root"
	cp tests/blockflush.py "$B/root/blockflush.py"
	{
		echo '#!/bin/bash'
		echo "PYTHONHOME=/usr PYTHONPATH=/usr/lib/python312.zip timeout 300 python3 /blockflush.py $1 2>&1"
		echo 'poweroff -f'
	} > "$B/root/test.sh"
	chmod +x "$B/root/test.sh"
	(cd "$B/root" && find . -print0 | cpio --null -o -H newc --owner=0:0 > ../iso/boot/initramfs.cpio 2>/dev/null)
	rm -rf "$B/root"
	cp build/ranix.elf "$B/iso/boot/ranix.elf"
	printf 'set timeout=0\nset default=0\nmenuentry "Ranix" {\n  multiboot2 /boot/ranix.elf ranix.disk.rw=all\n  module2 /boot/initramfs.cpio\n}\n' > "$B/iso/boot/grub/grub.cfg"
	grub-mkrescue -o "$B/bf.iso" "$B/iso" >/dev/null 2>&1
}
disk() {       # NAME MIB: a 40 MiB ext4 at the start of it
	truncate -s "$2M" "$B/$1.img"
	"$MKFS" -q -F "$B/$1.img" 40M
}
drive() { echo "id=$1,file=$B/$1.img,if=none,format=raw,cache=writeback"; }

boot_iso ""
disk virtio 48; disk sata 49; disk usb 50; disk nvme 51
truncate -s 8M "$B/loopfs.img"; "$MKFS" -q -F "$B/loopfs.img"
"$DEBUGFS" -w -R "write $B/loopfs.img loopfs.img" "$B/virtio.img" >/dev/null 2>&1
truncate -s 52M "$B/vfat.img"; "$MKFAT" "$B/vfat.img" >/dev/null
LOG=build/serial-blockflush.log
: > "$LOG"; : > "$B/trace.log"
timeout 500 $QEMU -smp 2 -m 1G -display none -no-reboot -serial file:"$LOG" -boot d -cdrom "$B/bf.iso" \
	-qmp unix:"$B/qmp",server=on,wait=off -trace enable=pci_nvme_flush_ns,file="$B/trace.log" \
	-drive "$(drive virtio)" -device virtio-blk-pci,drive=virtio \
	-drive "$(drive vfat)" -device virtio-blk-pci,drive=vfat \
	-device ich9-ahci,id=ahci -drive "$(drive sata)" -device ide-hd,drive=sata,bus=ahci.0 \
	-device qemu-xhci -drive "$(drive usb)" -device usb-storage,drive=usb \
	-drive "$(drive nvme)" -device nvme,drive=nvme,serial=bfnvme1 &
q=$!
timeout 490 python3 -I tests/blockflushhost.py "$LOG" "$B/qmp" "$B/trace.log" 8 virtio sata usb nvme vfat || fail=1
wait $q

boot_iso fail
disk virtio 48; disk usb 50
LOG=build/serial-blockflushfail.log
timeout 300 $QEMU -smp 2 -m 1G -display none -no-reboot -serial file:"$LOG" -boot d -cdrom "$B/bf.iso" \
	-drive "$(drive virtio)" -device virtio-blk-pci,drive=virtio -device qemu-xhci -device usb-storage,drive=usb \
	-drive "id=usb,if=none,cache=writeback,driver=raw,file.driver=blkdebug,file.image.driver=file,file.image.filename=$B/usb.img,file.inject-error.0.event=none,file.inject-error.0.iotype=flush,file.inject-error.0.errno=5" || true
grep -aE "^BF(ERR|NOTE|FAILDISK)" "$LOG" | tr -d '\r'
grep -aq "^BFFAILDISK PASS" "$LOG" || fail=1
rm -rf "$B"
[ $fail = 0 ] && echo "[blockflushboot] PASS" || echo "[blockflushboot] FAIL"
exit $fail
