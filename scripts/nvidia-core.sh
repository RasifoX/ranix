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
make -C "$DIR/src/src/nvidia" -j"${JOBS:-8}" >"$DIR/build.log" 2>&1 || { tail -n 20 "$DIR/build.log"; exit 1; }
ln -sf src/src/nvidia/_out/Linux_x86_64/nv-kernel.o "$DIR/nv-kernel.o"
echo "$VERSION" >"$DIR/version"
echo "$DIR/nv-kernel.o"
