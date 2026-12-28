#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# The initramfs of a distribution as it is: several archives one after another,
# plain and compressed, hard links, every kind of file, and images with a fault
# in them, whose files before the fault must be there and whose message must name
# it (tests/initramfs/make.py and init.c). x86_64, a kernel that is built.
#   initramfsboot.sh [KERNEL] [KIND...]   KERNEL: build/ranix.elf, or a Linux bzImage
# (Linux keeps a part of a damaged file, so it gets the undamaged image only)
set -u
cd "$(dirname "$0")/.."
K=${1:-build/ranix.elf}; [ $# = 0 ] || shift
[ $# = 0 ] && for k in gzip zstd lz4 xz; do command -v $k >/dev/null && set -- "$@" $k; done
W=$(mktemp -d "${TMPDIR:-/tmp}/initramfs.XXXXXX"); trap 'rm -rf "$W"' EXIT
${CC:-gcc} -static -O2 -Wall -o "$W/init" tests/initramfs/init.c && python3 tests/initramfs/make.py "$W/init" "$W/img" "$@" || exit 1
Q=${QEMU_CMD:-qemu-system-x86_64 -enable-kvm -cpu host}
images=img
case $K in *.elf) images="img img.cut img.bad img.bz2";; esac
rc=0
for i in $images; do
	[ -f "$W/$i" ] || continue
	timeout 60 $Q -smp 1 -m 512M -display none -no-reboot -nic none -serial file:"$W/$i.log" -monitor none \
		-kernel "$K" -initrd "$W/$i" -append "console=ttyS0 quiet panic=-1" >/dev/null 2>&1
	tr -d '\r' < "$W/$i.log" > "$W/log"
	echo "[$i] $(grep -a "initrd: .*byte" "$W/log" | sed 's/.*initrd: /initrd: /' | head -1)"
	grep -a "^INITRAMFS" "$W/log" | head -20
	grep -aq "^INITRAMFS OK" "$W/log" || { rc=1; tail -5 "$W/log"; }
	[ $i = img ] || grep -aq "initrd: .*byte" "$W/log" || { echo "FAIL: no message"; rc=1; }
done
[ $rc = 0 ] && echo "[initramfs] PASS" || echo "[initramfs] FAIL"
exit $rc
