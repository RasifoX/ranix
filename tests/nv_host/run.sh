#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# Build and run the NVIDIA probe against its PCI/MMIO model natively; any host compiler works.
set -e
D=$(cd "$(dirname "$0")" && pwd)
O=$(mktemp -d)
trap 'rm -rf "$O"' EXIT
# musl toolchains (Alpine, so Ranix building itself) ship no ASan/UBSan runtime:
# the model still runs, only without the sanitizers.
SAN="-fsanitize=address,undefined"
echo "int main(void){return 0;}" | ${CC:-cc} $SAN -x c - -o "$O/probe" 2>/dev/null ||
	{ SAN=; echo "note: no sanitizer runtime in ${CC:-cc}, model built without it" >&2; }
${CC:-cc} -std=gnu11 -Wall -Wextra -Werror -g $SAN -I"$D/stub" "$D/model.c" \
	"$D/../../drivers/gpu/nvidia/nv_chip.c" "$D/../../drivers/gpu/nvidia/nv_probe.c" -o "$O/nv_model"
"$O/nv_model"
