#!/bin/bash
# SPDX-License-Identifier: EUPL-1.2
# windemo.sh: a Linux program and a Windows program in one session of one Ranix
# guest: they pass data by a pipe and by files, and ps shows both. The kernel
# runs both itself; there is no emulator and no second machine in the guest.
#
#   scripts/windemo.sh [KERNEL [WINBUILD]]      default: build/ranix.elf build/win
#
# First: make -C userspace/win (and a kernel). BITS=32 takes the program as
# 32-bit code (make -C userspace/win x86). Needs qemu, grub-mkrescue, busybox,
# gcc and mingw-w64. Ends with 0 if the session came to its right end.
set -eu
umask 022
HERE=$(cd "$(dirname "$0")/.." && pwd)
KERNEL=${1:-$HERE/build/ranix.elf}
WIN=${2:-$HERE/build/win}
D=$HERE/userspace/win/demo
CC32=i686-w64-mingw32-gcc CC64=x86_64-w64-mingw32-gcc
[ "${BITS:-64}" = 32 ] && CC=$CC32 || CC=$CC64
for f in "$KERNEL" "$WIN/winstart" "$WIN/ntdll.dll"; do [ -f "$f" ] || { echo "windemo.sh: $f is not there" >&2; exit 2; }; done
for p in qemu-system-x86_64 grub-mkrescue busybox gcc cpio $CC; do command -v $p > /dev/null || { echo "windemo.sh: needs $p" >&2; exit 2; }; done

B=$(mktemp -d "${TMPDIR:-/tmp}/windemo.XXXXXX")
trap 'rm -rf "$B"' EXIT
R=$B/root
mkdir -p $R/bin $R/dev $R/proc $R/tmp $R/etc $R/lib64 $R/demo $B/iso/boot/grub
gcc -static -O2 -Wall -o $R/demo/meter $D/meter.c
$CC -O2 -Wall -o $R/demo/report.exe $D/report.c
cp $D/session.sh $R/init; chmod 755 $R/init
DESTDIR=$R $HERE/userspace/win/install.sh "$WIN"
rm -rf $R/usr/lib/ranix/win/unix                # X11, sound: not asked for here
cp "$(command -v busybox)" $R/bin/busybox
for a in $(busybox --list); do [ -e $R/bin/$a ] || ln -s busybox $R/bin/$a; done
# the libraries of busybox and winstart, where they are named
for l in $(ldd $R/bin/busybox "$WIN/winstart" | grep -o '/[^ ]*' | grep -v ':$' | sort -u); do
	mkdir -p $R$(dirname $l); cp -L $l $R$l
done
(cd $R && find . | cpio -o -H newc --owner=0:0 --quiet) > $B/iso/boot/initramfs.cpio
cp "$KERNEL" $B/iso/boot/ranix.elf
printf 'set timeout=0\nmenuentry "Ranix" {\n\tmultiboot2 /boot/ranix.elf\n\tmodule2 /boot/initramfs.cpio\n}\n' > $B/iso/boot/grub/grub.cfg
grub-mkrescue -o $B/demo.iso $B/iso > $B/grub.log 2>&1 || { cat $B/grub.log >&2; exit 2; }

[ -w /dev/kvm ] && CPU="-enable-kvm -cpu host" || CPU="-cpu max"
timeout 100 qemu-system-x86_64 $CPU -smp ${SMP:-4} -m 1G -display none -no-reboot -nic none -monitor none -serial stdio \
	-boot d -cdrom $B/demo.iso < /dev/null 2> $B/qemu.log | tr -d '\r' | tee $B/log | sed -un '/DEMO-BEGIN$/,/^DEMO-[OF]/p'
grep -q '^DEMO-OK$' $B/log || { echo "windemo.sh: no right end; the last of the console:" >&2; tail -20 $B/log >&2; cat $B/qemu.log >&2; exit 1; }
