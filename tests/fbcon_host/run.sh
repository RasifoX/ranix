#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# kernel/tty/fb_tty.c run natively (model.c): random console output, drawn at
# random moments. FBCON_RUNS: how many runs (400), each with its own seed;
# "run.sh SEED" repeats one. FBCON_ASAN=1: with AddressSanitizer.
set -e
D=$(cd "$(dirname "$0")" && pwd)
T=$(cd "$D/../.." && pwd)
case $(uname -m) in
	x86_64|amd64) A=x86_64 ;;
	aarch64|arm64) A=aarch64 ;;
	*) echo "fbcon: SKIP (no kernel headers for $(uname -m))"; exit 0 ;;
esac
O=$(mktemp -d)
trap 'rm -rf "$O"' EXIT
CC=${CC:-cc}
SAN=
[ -z "$FBCON_ASAN" ] || SAN="-fsanitize=address,undefined -fno-omit-frame-pointer"
export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0}
W="-std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare"
sh "$T/scripts/genconfig.sh" "$T/defconfig" "$O/inc/generated/autoconf.h" "$O/auto.conf"
K="-ffreestanding -nostdinc -fno-builtin -fno-strict-aliasing -I$T/include -I$T/drivers -I$T -I$T/arch/$A/include -I$O/inc -I$T/kernel/tty"
$CC $W $SAN $K -c "$D/model.c" -o "$O/model.o"
$CC $W $SAN -c "$D/hostio.c" -o "$O/hostio.o"
$CC $SAN "$O"/*.o -o "$O/fbcon"
"$O/fbcon" "${FBCON_RUNS:-400}" $1
