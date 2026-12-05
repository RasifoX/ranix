#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# kernel/net/netconsole.c built as the kernel builds it and run natively (ASan
# where the toolchain has it) against scenario.c's fake device, one process per
# case: the option is read once, as at boot. Prints "netconsole: OK".
set -e
D=$(cd "$(dirname "$0")" && pwd)
T=$(cd "$D/../.." && pwd)
case $(uname -m) in
	x86_64|amd64) A=x86_64 ;;
	aarch64|arm64) A=aarch64 ;;
	*) echo "netconsole: SKIP (no kernel headers for $(uname -m))"; exit 0 ;;
esac
O=$(mktemp -d)
trap 'rm -rf "$O"' EXIT
CC=${CC:-cc}
sh "$T/scripts/genconfig.sh" "$T/defconfig" "$O/inc/generated/autoconf.h" "$O/auto.conf"
SAN=-fsanitize=address
echo 'int main(void){return 0;}' | $CC $SAN -x c - -o "$O/san.probe" 2>/dev/null || SAN=
K="-std=gnu11 -ffreestanding -nostdinc -O1 -g -w -fno-strict-aliasing $SAN -I$T/include -I$T/drivers -I$T -I$T/arch/$A/include -I$O/inc"
$CC $K -c "$T/kernel/net/netconsole.c" -o "$O/nc.o"
$CC $K -c "$D/scenario.c" -o "$O/sc.o"
$CC $SAN "$O/nc.o" "$O/sc.o" -o "$O/nctest"
bad=0
run() { # NC_CMDLINE-or-"-" case
	if [ "$1" = - ]; then env -u NC_CMDLINE "$O/nctest" "$2" || bad=1
	else NC_CMDLINE="$1" "$O/nctest" "$2" || bad=1; fi
}
run "7000@10.1.2.3/eth0,7001@203.0.113.7/aa:bb:cc:dd:ee:ff" full
run "@/,@10.0.0.9/" defaults
run "@/eth1,@10.0.0.9/" otherdev
run "@/,@10.0.0.9/" nopoll
run "@/,@10.0.0.9/" busy
run "@/,@10.0.0.9/" panic
run - off
run - runtime
for o in "@/eth0" "@/,@/" "6665@1.2.3/eth0,@1.2.3.4/" "@/,@1.2.3.4/zz:bb:cc:dd:ee:ff" \
         "99999@/,@1.2.3.4/" "@/,@1.2.3.4" "@/toolongname0,@1.2.3.4/" "@/,@1.2.3.400/"; do
	run "$o" off
done
[ $bad = 0 ] && echo "netconsole: OK" || { echo "netconsole: FAILED"; exit 1; }
