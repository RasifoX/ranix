#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# Build and run the HD Audio model (controller + ALC269) natively; any host compiler works.
set -e
D=$(cd "$(dirname "$0")" && pwd)
O=$(mktemp -d)
# musl toolchains (Alpine, so Ranix building itself) ship no ASan/UBSan runtime:
# the model still runs, only without the sanitizers.
SAN="-fsanitize=address,undefined"
echo "int main(void){return 0;}" | ${CC:-gcc} $SAN -x c - -o "$O/probe" 2>/dev/null ||
	{ SAN=; echo "note: no sanitizer runtime in ${CC:-gcc}, model built without it" >&2; }
${CC:-gcc} -std=gnu11 -Wall -Wextra -Wno-unused-function -g $SAN -I"$D/stub" "$D/model.c" -o "$O/hda_model"
rc=0; "$O/hda_model" || rc=$?
rm -rf "$O"
exit $rc
