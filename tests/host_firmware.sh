#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# kernel/firmware.c on the host. Needs zstd and xz.
set -eu
cd "$(dirname "$0")/.."
W=$(mktemp -d "${TMPDIR:-/tmp}/firmware.XXXXXX"); trap 'rm -rf "$W"' EXIT
${CC:-cc} -std=gnu11 -O1 -g -Wall -Wextra -DHOST_TEST -I. -Iinclude -fsanitize=address,undefined -fno-sanitize-recover=all \
	-o "$W/t" tests/host_firmware.c kernel/lib/{unpack,window,inflate,zstd,xz,lz4_legacy,xxh64,crc32,sha256}.c
seq 200000 > "$W/raw"; cp "$W/raw" "$W/plain"; cp "$W/raw" "$W/both"
zstd -q -19 "$W/raw" -o "$W/z.zst"; xz --check=crc32 -c "$W/raw" > "$W/x.xz"
head -c 3000 "$W/z.zst" > "$W/cut.zst"; cp "$W/cut.zst" "$W/both.zst"
"$W/t" "$W"
