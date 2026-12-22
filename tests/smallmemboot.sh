#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# A machine with 8 MB of memory boots to a shell and stays of use
# (userspace/smallmem_init.c says what is checked). The kernel is started without
# a boot loader, through its PVH entry (arch/x86_64/pvh.c), so this is the test
# of that way to boot as well. The initramfs holds a 2 MB file: with the archive
# kept until all of it is unpacked, as before, the two do not fit.
#
# Usage: make tinyconfig && make ARCH=x86_64 build/ranix.elf && bash tests/smallmemboot.sh
#   MEM=8M  KERNEL=build/ranix.elf (a Linux bzImage works too)  BIG=2048 (KB)  SMP=1
set -u
cd "$(dirname "$0")/.."
B=build/smallmem.$$
LOG=build/serial-smallmem.log
QEMU=${QEMU_CMD:-qemu-system-x86_64}
rm -rf "$B"; mkdir -p "$B/root/bin" "$B/root/dev"
CC=${CC_USER:-musl-gcc}
$CC -static -Os -s -o "$B/root/init" userspace/smallmem_init.c || exit 1
$CC -static -Os -s -w -o "$B/root/bin/sh" userspace/sh.c || exit 1
echo "hello from a small machine" > "$B/root/hello"
python3 -I -c 'import sys, array; sys.stdout.buffer.write(array.array("I", range(int(sys.argv[1]) * 256)).tobytes())' "${BIG:-2048}" > "$B/root/big"
(cd "$B/root" && find . -print0 | cpio --null -o -H newc --owner=0:0 > ../initramfs.cpio 2>/dev/null)
timeout "${SMALLMEM_TIMEOUT:-60}" $QEMU ${QEMU_CPU:--enable-kvm -cpu host} -smp "${SMP:-1}" -m "${MEM:-8M}" -display none -no-reboot -nic none \
	-serial file:"$LOG" -kernel "${KERNEL:-build/ranix.elf}" -initrd "$B/initramfs.cpio" -append "console=ttyS0 panic=1 ${APPEND:-}"
rm -rf "$B"
tr -d '\r' < "$LOG" | grep -a -E "SMALLMEM: |kernel panic|  stop |out of memory|Out of memory" | head -20
if grep -aq "^SMALLMEM-OK" "$LOG"; then
	echo "[smallmemboot] PASS: ${MEM:-8M}"
	exit 0
fi
echo "[smallmemboot] FAIL: ${MEM:-8M}"
tail -5 "$LOG"
exit 1
