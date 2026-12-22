#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# Builds codec.c natively and runs it over the codecs in codecs/ (or the files
# given: the text of /proc/asound/card*/codec#* of any system); any host compiler works.
set -e
D=$(cd "$(dirname "$0")" && pwd)
O=$(mktemp -d)
# musl toolchains (Alpine, so Ranix building itself) ship no ASan/UBSan runtime:
# the test still runs, only without the sanitizers.
SAN="-fsanitize=address,undefined"
echo "int main(void){return 0;}" | ${CC:-gcc} $SAN -x c - -o "$O/probe" 2>/dev/null ||
	{ SAN=; echo "note: no sanitizer runtime in ${CC:-gcc}, the test is built without it" >&2; }
${CC:-gcc} -std=gnu11 -Wall -Wextra -Wno-unused-function -g $SAN -I"$D/stub" -I"$D/../../include" \
	-I"$D/../../drivers/sound" "$D/codec.c" -o "$O/codec"
[ $# -gt 0 ] || set -- "$D"/codecs/*
rc=0; "$O/codec" "$@" || rc=$?
rm -rf "$O"
exit $rc
