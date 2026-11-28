#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# Build and run the MT7922 register bring-up, firmware parser, DMA rings and
# firmware boot against models of the card, natively; any host compiler works. MT7922_FW_DIR: a directory with
# the linux-firmware files WIFI_MT7922_patch_mcu_1_1_hdr.bin and
# WIFI_RAM_CODE_MT7922_1.bin, to parse the real images too.
set -e
D=$(cd "$(dirname "$0")" && pwd)
O=$(mktemp -d)
trap 'rm -rf "$O"' EXIT
SAN="-fsanitize=address,undefined"
echo "int main(void){return 0;}" | ${CC:-cc} $SAN -x c - -o "$O/probe" 2>/dev/null ||
	{ SAN=; echo "note: no sanitizer runtime in ${CC:-cc}, model built without it" >&2; }
${CC:-cc} -std=gnu11 -Wall -Wextra -Werror -g $SAN -I"$D/stub" "$D/model.c" \
	"$D/../../drivers/net/mt7922_hw.c" "$D/../../drivers/net/mt7922_fw.c" -o "$O/mt_model"
"$O/mt_model" "${MT7922_FW_DIR:-}"
${CC:-cc} -std=gnu11 -Wall -Wextra -Werror -g $SAN -I"$D/stub" "$D/mcu_model.c" \
	"$D/../../drivers/net/mt7922_mcu.c" "$D/../../drivers/net/mt7922_hw.c" "$D/../../drivers/net/mt7922_fw.c" -o "$O/mcu_model"
"$O/mcu_model" "${MT7922_FW_DIR:-}"
