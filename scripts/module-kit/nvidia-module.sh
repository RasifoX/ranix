#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
#
# Builds nvidia.ko, the driver for NVIDIA cards (docs/NVIDIA.md), for the kernel this
# directory belongs to. It fetches NVIDIA's open kernel modules (MIT) and builds their
# core with their own makefile, then the part between it and Ranix.
#   nvidia-module.sh [DIR]      DIR: where to work, ./nvidia-build; a core that
#                               nvidia-core.sh built there before is used again
set -eu
export LC_ALL=C
kit=$(cd "$(dirname "$0")" && pwd)
dir=${1:-nvidia-build}
mkdir -p "$dir"
dir=$(cd "$dir" && pwd)
case $kit$dir in *[[:space:]]*) echo "$dir: choose a directory without a space in its path" >&2; exit 2 ;; esac
version=$(sed -n 's/^VERSION=//p' "$kit/nvidia-core.sh")
if [ "$(cat "$dir/version" 2>/dev/null)" != "$version" ] || [ ! -f "$dir/nv-modeset-kernel.o" ]; then
	sh "$kit/nvidia-core.sh" "$dir"
fi
src=$kit/nvidia
"$kit/ranix-module.sh" "$dir/nvidia.ko" "$src"/*.c "$src"/*.S "$dir/nv-kernel.o" "$dir/nv-modeset-kernel.o" -- \
	-I"$src/std" -isystem "$("${CC:-clang}" -print-file-name=include)" \
	-isystem "$dir/src/kernel-open/common/inc" -isystem "$dir/src/kernel-open/nvidia" \
	-isystem "$dir/src/src/nvidia-modeset/os-interface/include" -isystem "$dir/src/src/nvidia-modeset/interface" \
	-DNVRM -D__linux__ -DNV_VERSION_STRING="\"$version\""
echo "$dir/nvidia.ko: insmod it, as root"
