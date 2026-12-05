#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# kernel/fs/pagefile.c (the data store of tmpfs, ramfs and memfd) built as the
# kernel builds it and run natively under AddressSanitizer with LeakSanitizer,
# on pages from the host's allocator: scenario.c checks fallocate's accounting
# and rollback. Prints "pagefile: OK"; SKIP on a host the kernel headers do not
# cover. TMPDIR: where the build goes.
set -e
D=$(cd "$(dirname "$0")" && pwd)
T=$(cd "$D/../.." && pwd)
case $(uname -m) in
	x86_64|amd64) A=x86_64 ;;
	*) echo "pagefile: SKIP (the direct-map trick needs x86_64, not $(uname -m))"; exit 0 ;;
esac
O=$(mktemp -d)
trap 'rm -rf "$O"' EXIT
CC=${CC:-cc}
sh "$T/scripts/genconfig.sh" "$T/defconfig" "$O/inc/generated/autoconf.h" "$O/auto.conf"
# ASan where the toolchain has it (glibc hosts); musl toolchains (Fjord) lack libasan
SAN=-fsanitize=address
echo 'int main(void){return 0;}' | $CC $SAN -x c - -o "$O/san.probe" 2>/dev/null || SAN=
K="-std=gnu11 -ffreestanding -nostdinc -O1 -g -w -fno-strict-aliasing $SAN -I$T/include -I$T/drivers -I$T -I$T/arch/$A/include -I$O/inc"
$CC $K -c "$T/kernel/fs/pagefile.c" -o "$O/pagefile.o"
$CC $K -c "$D/scenario.c" -o "$O/scenario.o"
$CC $SAN "$O/pagefile.o" "$O/scenario.o" -o "$O/pftest"
ASAN_OPTIONS=detect_leaks=1 "$O/pftest" | sed 's/^pf:/pagefile:/'
