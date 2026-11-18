#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# ranix.safe, the mode a USB stick boots in on someone else's computer: Ranix
# boots with it beside a disk the boot line did not allow, root tries to lift
# the protection, write, swap and set the hardware clock (tests/safeboot_init.sh,
# userspace/test_safemode.c), and the disk image hashes the same afterwards.
# x86_64, AHCI. QEMU_CMD as for make test.
set -u
cd "$(dirname "$0")/.."
LOG=build/serial-safeboot.log
Q=${QEMU_CMD:-qemu-system-x86_64 -enable-kvm -cpu host -device isa-debug-exit,iobase=0x501,iosize=1}

make ARCH=x86_64 build/gpt-test.img >/dev/null 2>&1 || { echo "[safeboot] disk image build failed"; exit 1; }
rm -f ranix.iso build/initramfs.cpio   # built again with tests/safeboot_init.sh as /test.sh
make ARCH=x86_64 ISO_CMDLINE=ranix.safe TEST_SCRIPT=tests/safeboot_init.sh iso >/dev/null 2>&1 \
	|| { echo "[safeboot] iso build failed"; exit 1; }
cp build/gpt-test.img build/safe-disk.img
before=$(sha256sum build/safe-disk.img | cut -c1-64)
rm -f "$LOG"
timeout 240 $Q -smp 2 -m 1G -display none -serial file:"$LOG" -boot d -cdrom ranix.iso \
	-drive id=d0,file=build/safe-disk.img,format=raw,if=none,cache=directsync \
	-device ich9-ahci,id=ahci -device ide-hd,drive=d0,bus=ahci.0 >/dev/null 2>&1 || true
after=$(sha256sum build/safe-disk.img | cut -c1-64)
rm -f ranix.iso build/initramfs.cpio   # the next make test builds its own, with its own test.sh

grep -a "PASS:\|FAIL:\|SAFEMODE:\|SAFEBOOT:CMDLINE" "$LOG" | tr -d '\r'
ok=$(grep -ac "^SAFEMODE:OK" "$LOG")
echo "[safeboot] disk before $before"
echo "[safeboot] disk after  $after"
if [ "$ok" = 2 ] && [ "$before" = "$after" ]; then
	echo "[safeboot] PROOF: PASS"
	exit 0
fi
echo "[safeboot] PROOF: FAIL"
tail -15 "$LOG"
exit 1
