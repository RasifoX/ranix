#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# init can be a script. init=/etc/rcinit.sh names a "#!/bin/sh -e" script: the
# kernel must run /bin/sh with -e and the script's path, as execve and Linux's
# kernel_init do. Before, only an ELF init ran and a script stopped the boot
# with "elf_load failed" (the modem's busybox initramfs /init).
#
# Usage: ARCH=x86_64 bash tests/scriptinitboot.sh   (after make ARCH=x86_64 initramfs build/ranix.elf)
set -u
cd "$(dirname "$0")/.."
B=build/scriptinit
LOG=build/serial-scriptinit.log
QEMU=${QEMU_CMD:-qemu-system-x86_64}
rm -rf "$B"; mkdir -p "$B/iso/boot/grub"
cp -a build/initramfs "$B/root"
printf '#!/bin/sh -e\necho "SCRIPTINIT-RAN $0 $-"\npoweroff -f\n' > "$B/root/etc/rcinit.sh"
chmod +x "$B/root/etc/rcinit.sh"
(cd "$B/root" && find . -print0 | cpio --null -o -H newc --owner=0:0 > ../iso/boot/initramfs.cpio 2>/dev/null)
rm -rf "$B/root"
cp build/ranix.elf "$B/iso/boot/ranix.elf"
printf 'set timeout=0\nset default=0\nmenuentry "Ranix" {\n  multiboot2 /boot/ranix.elf init=/etc/rcinit.sh\n  module2 /boot/initramfs.cpio\n}\n' > "$B/iso/boot/grub/grub.cfg"
grub-mkrescue -o "$B/kd.iso" "$B/iso" >/dev/null 2>&1
rm -f "$LOG"
timeout 120 $QEMU -smp 2 -m 1G -display none -no-reboot -serial file:"$LOG" -boot d -cdrom "$B/kd.iso" || true
rm -rf "$B"
grep -a -E "init:|SCRIPTINIT|stop " "$LOG" | head -4
if grep -aq "SCRIPTINIT-RAN /etc/rcinit.sh .*e" "$LOG"; then
	echo "[scriptinitboot] PASS: the script ran as init, through its interpreter with its argument"
	exit 0
fi
echo "[scriptinitboot] FAIL"
exit 1
