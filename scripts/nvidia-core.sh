#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
#
# Fetches NVIDIA's open kernel modules (MIT) and builds their core, the part that is
# the same for every system, for nvidia-module.sh. Nothing of it is in
# this tree, and neither is the firmware, which comes with NVIDIA's driver package:
# /lib/firmware/nvidia/VERSION/ of the system that is to use the card.
#
#   scripts/nvidia-core.sh DIR      nvidia-module.sh does this itself
set -eu
VERSION=620.85.02
SHA256=afdbd06c129d83834caee49d9764ac8fe0afb2dd07e6030db776ef18befaad58
URL=https://github.com/NVIDIA/open-gpu-kernel-modules/archive/refs/tags/$VERSION.tar.gz
DIR=${1:?usage: nvidia-core.sh DIR}
mkdir -p "$DIR"
DIR=$(cd "$DIR" && pwd)
tar=$DIR/$VERSION.tar.gz
[ -f "$tar" ] || curl -fsSL -o "$tar" "$URL"
echo "$SHA256  $tar" | sha256sum -c -
rm -rf "$DIR/src"
mkdir "$DIR/src"
tar -xzf "$tar" -C "$DIR/src" --strip-components=1
# One change. Ranix maps system memory write-back only, so the card has to look in the
# caches at every access. The core sees to that when it finds itself in a virtual
# machine, and lets the card pass them by on a real one: here it is the first always.
f=$DIR/src/src/nvidia/src/kernel/platform/chipset/chipset_pcie.c
awk '/Disable NOSNOOP bit for Passthrough/ { near = 4 }
     near-- > 0 && sub(/if \(IS_PASSTHRU\(pGpu\)\)/, "if (NV_TRUE) /* Ranix: always */") { n++ }
     { print } END { exit n != 1 }' "$f" >"$f.new" || { echo "$f: not the source this was written for" >&2; exit 1; }
mv "$f.new" "$f"
for part in nvidia nvidia-modeset; do
	make -C "$DIR/src/src/$part" -j"${JOBS:-8}" >"$DIR/build.log" 2>&1 || { tail -n 20 "$DIR/build.log"; exit 1; }
done
ln -sf src/src/nvidia/_out/Linux_x86_64/nv-kernel.o "$DIR/nv-kernel.o"
# the two share names of their own; only what the system calls is seen from outside
objcopy -w --keep-global-symbol='nvKms*' "$DIR/src/src/nvidia-modeset/_out/Linux_x86_64/nv-modeset-kernel.o" "$DIR/nv-modeset-kernel.o"
echo "$VERSION" >"$DIR/version"
echo "$DIR/nv-kernel.o"
