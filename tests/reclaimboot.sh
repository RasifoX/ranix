#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# Clean file cache is handed back when an allocation finds nothing free. Casper's
# update service saw fork fail with ENOMEM while 3.6 GB of clean ext2 cache sat
# in RAM: the buddy allocator gave up without reclaiming (11-30). Here an ext2
# disk with a 400 MB file is read through, filling the cache to its limit; then
# test_reclaimfork takes all free memory but 6 MB and forks 400 children. Every
# fork must succeed, and /proc/vmstat direct_reclaim must have counted.
#
# Usage: ARCH=x86_64 bash tests/reclaimboot.sh   (after make ARCH=x86_64 initramfs build/ranix.elf; needs mke2fs and KVM)
set -u
cd "$(dirname "$0")/.."
B=build/reclaimboot
LOG=build/serial-reclaim.log
rm -rf "$B"; mkdir -p "$B/iso/boot/grub" "$B/fs"
cp -a build/initramfs "$B/root"
cat > "$B/root/etc/rcinit.sh" <<'RC'
#!/bin/sh
mkdir -p /mnt3
mount -t ext2 /dev/nvme0n1 /mnt3 && echo MOUNTED
cat /mnt3/big > /dev/null; echo "READ $(grep -E '^(MemFree|Cached)' /proc/meminfo | tr -s ' ' | tr '\n' ' ')"
/bin/test_reclaimfork 2>&1 | sed "s/^/RF /"
echo "VMSTAT $(grep direct_reclaim /proc/vmstat)"
poweroff -f
RC
chmod +x "$B/root/etc/rcinit.sh"
(cd "$B/root" && find . -print0 | cpio --null -o -H newc --owner=0:0 > ../iso/boot/initramfs.cpio 2>/dev/null)
rm -rf "$B/root"
cp build/ranix.elf "$B/iso/boot/ranix.elf"
printf 'set timeout=0\nset default=0\nmenuentry "Ranix" {\n  multiboot2 /boot/ranix.elf init=/etc/rcinit.sh ranix.disk.rw=all\n  module2 /boot/initramfs.cpio\n}\n' > "$B/iso/boot/grub/grub.cfg"
grub-mkrescue -o "$B/kd.iso" "$B/iso" >/dev/null 2>&1
head -c 400M /dev/urandom > "$B/fs/big"
truncate -s 480M "$B/disk.img"
mke2fs -q -F -t ext2 -b 4096 -d "$B/fs" "$B/disk.img"
rm -rf "$B/fs"
rm -f "$LOG"
timeout 600 qemu-system-x86_64 -enable-kvm -cpu host -smp 4 -m 1G -display none -no-reboot \
	-machine kernel-irqchip=split -serial file:"$LOG" -boot d -cdrom "$B/kd.iso" \
	-drive file="$B/disk.img",if=none,id=nv,format=raw -device nvme,serial=reclaim,drive=nv 2>/dev/null || true
rm -rf "$B"
grep -a -E "MOUNTED|READ|^RF|VMSTAT|panic|PANIC|Out of memory|killed" "$LOG" | head -12 | sed "s/^/[reclaimboot] /"
echo "[reclaimboot] buddy out of memory lines: $(grep -a -c "buddy out of memory" "$LOG")"
if grep -aq "^MOUNTED" "$LOG" && grep -aq "^RF OK" "$LOG"; then
	echo "[reclaimboot] PASS"; exit 0
fi
echo "[reclaimboot] FAIL"; exit 1
