#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# A phone that shares its connection over USB is the only network: its DNS server
# is the system's (/etc/resolv.conf, /proc/net/pnp). With a network card beside it
# the card's server stays, and with one that has a fixed address what was written
# in /etc/resolv.conf. 2 MB come in over the link without a frame of ours
# thrown away.
#
# Usage: bash tests/usbdnsboot.sh   (after make ARCH=x86_64 build/ranix.elf)
set -u
cd "$(dirname "$0")/.."
B=build/usbdns.$$
LOG=build/serial-usbdns.log
QEMU=${QEMU_CMD:-qemu-system-x86_64}
bad=0
want() { tr -d '\r' < "$LOG" | grep -aq "^$1$" || { echo "[usbdnsboot] $2: missing: $1"; bad=1; }; }
rm -rf "$B"; mkdir -p "$B/iso/boot/grub" "$B/root/dev" "$B/root/proc" "$B/root/etc"
${CC_USER:-musl-gcc} -static -O2 -w -o "$B/root/init" userspace/usbdns_init.c || exit 1
echo 'nameserver 10.0.2.3' > "$B/root/etc/resolv.conf"      # as in the images
(cd "$B/root" && find . -print0 | cpio --null -o -H newc --owner=0:0 > ../iso/boot/initramfs.cpio 2>/dev/null)
cp "${KERNEL:-build/ranix.elf}" "$B/iso/boot/ranix.elf"
iso()
{
	printf 'set timeout=0\nmenuentry "Ranix" {\n  multiboot2 /boot/ranix.elf ranix.usbnet=rndis %s\n  module2 /boot/initramfs.cpio\n}\n' "$1" > "$B/iso/boot/grub/grub.cfg"
	grub-mkrescue -o "$B/u.iso" "$B/iso" >/dev/null 2>&1
}
boot()
{
	rm -f "$LOG"
	timeout 60 $QEMU ${QEMU_CPU:--enable-kvm -cpu host} -smp 2 -m 512M -display none -no-reboot -serial file:"$LOG" "$@" \
		-device qemu-xhci -netdev "user,id=u0,net=172.20.10.0/24,dns=172.20.10.3,guestfwd=tcp:172.20.10.100:7-cmd:head -c 2097152 /dev/zero" \
		-device usb-net,netdev=u0 -boot d -cdrom "$B/u.iso" || true
	tr -d '\r' < "$LOG" | grep -a USBDNS
}
iso ""
boot -nic none
want 'USBDNS resolv: 172.20.10.3 end' "phone alone"
want 'USBDNS pnp: 172.20.10.3 end' "phone alone"
want 'USBDNS got 2097152 dropped 0' "phone alone"
boot -netdev user,id=n0 -device e1000,netdev=n0
want 'USBDNS resolv: 10.0.2.3 end' "beside a card"
want 'USBDNS pnp: 10.0.2.3 end' "beside a card"
iso "ip=10.0.2.15/24/10.0.2.2"
boot -netdev user,id=n0 -device e1000,netdev=n0
want 'USBDNS resolv: 10.0.2.3 end' "beside a card with a fixed address"
want 'USBDNS pnp: end' "beside a card with a fixed address"
rm -rf "$B"
[ $bad = 0 ] && echo "[usbdnsboot] PASS" || echo "[usbdnsboot] FAIL"
exit $bad
