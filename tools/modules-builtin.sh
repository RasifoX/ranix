#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# modules-builtin.sh [ARCH] [CONFIG]: print modules.builtin for a Ranix kernel
# of ARCH (x86_64, aarch64, arm, mips32; default x86_64) built from CONFIG
# (default .config, else defconfig). Run from the source root. The names are
# the Linux modules whose work Ranix does built in, the list /sys/module shows
# (builtin_modules[] in kernel/fs/sysfs.c). An image installs the output as
# /lib/modules/RELEASE/modules.builtin and runs depmod RELEASE; then modprobe
# and systemd-modules-load call those modules built in, not missing.
arch=${1:-x86_64}
cfg=${2:-.config}
[ -f "$cfg" ] || cfg=defconfig
case $arch in
x86_64)  bit=MOD_X86 ;;
aarch64) bit=MOD_ARM ;;
arm)     bit=MOD_A32 ;;
mips32)  bit=MOD_MIPS ;;
*) echo "usage: $0 [x86_64|aarch64|arm|mips32] [config]" >&2; exit 2 ;;
esac
sed -n '/builtin_modules\[\] = {$/,/^};$/p' kernel/fs/sysfs.c |
sed -n 's/^[[:space:]]*{ "\([^"]*\)", *\([^,]*\), *\([^ }]*\) }.*/\1;\2;\3/p' |
while IFS=";" read -r name arches on; do
	case $arches in *"$bit"*|*MOD_ALL*) ;; *) continue ;; esac
	case $on in
	1) ;;
	IS_ENABLED\(*\))
		opt=${on#IS_ENABLED(}; opt=${opt%)}
		grep -q "^$opt=y" "$cfg" || continue ;;
	*) continue ;;
	esac
	echo "kernel/ranix/$name.ko"
done
