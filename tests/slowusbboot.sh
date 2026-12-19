#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# A slow USB stick does not stop the machine. On the Nitro (29a) Fjord wrote to
# its USB stick, which takes tens of ms a command, and the desktop froze: the
# USB wait spun on CPU 0 without giving it up (the kernel is not preemptible),
# ext2 held its lock across the log and the in-place writes, and an fsync of a
# small file anywhere wrote back every ext2 mount. Here an ext3 image sits on
# qemu-xhci behind usb-storage throttled to 40 commands a second: beside a task
# writing and fsyncing on CPU 0, a task on each CPU opens and closes a file of
# the same fs; the worst open+close stays under 100 ms and the slowest of them
# manages 200 in 2.5 s (test_lockfair STRICT). And /tmp's fsync leaves the
# stick's dirty data alone (test_fsyncscope).
#
# Usage: ARCH=x86_64 bash tests/slowusbboot.sh   (after make ARCH=x86_64 initramfs build/ranix.elf; needs mke2fs and KVM)
set -u
cd "$(dirname "$0")/.."
B=build/slowusbboot
LOG=build/serial-slowusb.log
rm -rf "$B"; mkdir -p "$B/iso/boot/grub"
cp -a build/initramfs "$B/root"
cat > "$B/root/etc/rcinit.sh" <<'RC'
#!/bin/sh
mkdir -p /mnt3
mount -t ext2 $(for d in /dev/sd?; do dd if=$d bs=512 skip=2 count=1 2>/dev/null | grep -q RANIX-USB-DISK-OK && echo $d; done | head -1) /mnt3 && echo MOUNTED
for i in 1 2; do LOCKFAIR_STRICT=1 /bin/test_lockfair /mnt3 2>&1 | tail -2 | tr '\n' ' ' | sed "s/^/LOCKFAIR$i /"; echo; done
/bin/test_fsyncscope /mnt3 2>&1 | tail -1 | sed "s/^/FSYNCSCOPE /"
dmesg | grep -a "softlockup\|mutex: .*waited" | head -3
poweroff -f
RC
chmod +x "$B/root/etc/rcinit.sh"
(cd "$B/root" && find . -print0 | cpio --null -o -H newc --owner=0:0 > ../iso/boot/initramfs.cpio 2>/dev/null)
rm -rf "$B/root"
cp build/ranix.elf "$B/iso/boot/ranix.elf"
printf 'set timeout=0\nset default=0\nmenuentry "Ranix" {\n  multiboot2 /boot/ranix.elf init=/etc/rcinit.sh ranix.disk.rw=all\n  module2 /boot/initramfs.cpio\n}\n' > "$B/iso/boot/grub/grub.cfg"
grub-mkrescue -o "$B/kd.iso" "$B/iso" >/dev/null 2>&1
truncate -s 128M "$B/usb.img"
mke2fs -q -F -t ext3 -b 4096 "$B/usb.img"
rm -f "$LOG"
timeout 600 qemu-system-x86_64 -enable-kvm -cpu host -smp 4 -m 1G -display none -no-reboot \
	-machine kernel-irqchip=split -serial file:"$LOG" -boot d -cdrom "$B/kd.iso" \
	-device qemu-xhci,id=xh -drive if=none,id=u,format=raw,file="$B/usb.img",throttling.iops-total=40 \
	-device usb-storage,bus=xh.0,drive=u 2>/dev/null || true
rm -rf "$B"
grep -a -E "MOUNTED|LOCKFAIR|FSYNCSCOPE|softlockup|waited|panic|PANIC" "$LOG" | head -10 | sed "s/^/[slowusbboot] /"
if grep -aq "^MOUNTED" "$LOG" && [ "$(grep -a -c '^LOCKFAIR[12] .* OK' "$LOG")" = 2 ] &&
   grep -aq "^FSYNCSCOPE OK" "$LOG"; then
	echo "[slowusbboot] PASS"; exit 0
fi
echo "[slowusbboot] FAIL"; exit 1
