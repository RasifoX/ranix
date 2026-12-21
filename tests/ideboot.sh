#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# QEMU's default disk (PIIX IDE, plain -drive) reads and writes through the ATA
# driver, by DMA, without holding a CPU. The guest copies 64 KB of random data
# from sector 100 to sector 1000 (a read and a write) and flushes; the host
# finds the copy on the image. A softlockup or a CPU without ticks fails it.
# Before, the driver was PIO, polled and read-only: the 0.9.4 Debian image on
# this disk failed every write and stalled 5-15 s at a time in ata_read on KVM,
# and on TCG a CPU went without timer interrupts until the watchdog panicked.
#
# Usage: ARCH=x86_64 bash tests/ideboot.sh   (after make ARCH=x86_64 initramfs build/ranix.elf)
set -u
cd "$(dirname "$0")/.."
B=build/ideboot
LOG=build/serial-ideboot.log
QEMU=${QEMU_CMD:-qemu-system-x86_64}
rm -rf "$B"; mkdir -p "$B/iso/boot/grub"
cp -a build/initramfs "$B/root"
cat > "$B/root/test.sh" <<'T'
#!/bin/bash
dd if=/dev/sda of=/dev/sda bs=512 skip=100 seek=1000 count=128 conv=notrunc,fsync 2>/dev/null
echo "IDEBOOT-WROTE rc=$?"
sync
poweroff -f
T
chmod +x "$B/root/test.sh"
(cd "$B/root" && find . -print0 | cpio --null -o -H newc --owner=0:0 > ../iso/boot/initramfs.cpio 2>/dev/null)
rm -rf "$B/root"
cp build/ranix.elf "$B/iso/boot/ranix.elf"
printf 'set timeout=0\nset default=0\nmenuentry "Ranix" {\n  multiboot2 /boot/ranix.elf ranix.disk.rw=all\n  module2 /boot/initramfs.cpio\n}\n' > "$B/iso/boot/grub/grub.cfg"
grub-mkrescue -o "$B/ide.iso" "$B/iso" >/dev/null 2>&1
dd if=/dev/urandom of="$B/disk.img" bs=1M count=16 2>/dev/null
want=$(dd if="$B/disk.img" bs=512 skip=100 count=128 2>/dev/null | md5sum | cut -c1-32)
rm -f "$LOG"
timeout 240 $QEMU -smp 2 -m 1G -display none -no-reboot -serial file:"$LOG" \
	-drive file="$B/disk.img",format=raw -boot d -cdrom "$B/ide.iso" || true
got=$(dd if="$B/disk.img" bs=512 skip=1000 count=128 2>/dev/null | md5sum | cut -c1-32)
rm -rf "$B"
grep -a -E "ata: sd|IDEBOOT|softlockup|took no tick|kernel panic" "$LOG" | head -6
if grep -aq "IDEBOOT-WROTE rc=0" "$LOG" && [ "$got" = "$want" ] &&
   grep -aq "ata: sd[a-z]* .* DMA" "$LOG" && ! grep -aq "softlockup\|took no tick\|kernel panic" "$LOG"; then
	echo "[ideboot] PASS: read and written by DMA, the copy is on the disk"
	exit 0
fi
echo "[ideboot] FAIL (want $want got $got)"
exit 1
