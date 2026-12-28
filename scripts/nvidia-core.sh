#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
#
# Fetches NVIDIA's open kernel modules (MIT) and builds their core, the part that is
# the same for every system, for nvidia-module.sh. Nothing of it is in
# this tree, and neither is the firmware, which comes with NVIDIA's driver package:
# /lib/firmware/nvidia/VERSION/ of the system that is to use the card.
#
#   scripts/nvidia-core.sh DIR [--fetch]   nvidia-module.sh does this itself; --fetch: only the source
set -eu
VERSION=620.85.02
SHA256=afdbd06c129d83834caee49d9764ac8fe0afb2dd07e6030db776ef18befaad58
URL=https://github.com/NVIDIA/open-gpu-kernel-modules/archive/refs/tags/$VERSION.tar.gz
DIR=${1:?usage: nvidia-core.sh DIR}
mkdir -p "$DIR"
DIR=$(cd "$DIR" && pwd)
tar=$DIR/$VERSION.tar.gz
if ! echo "$SHA256  $tar" | sha256sum -c --status - 2>/dev/null; then
	curl -fL --retry 3 --progress-bar -o "$tar.part" "$URL"
	mv "$tar.part" "$tar"
	echo "$SHA256  $tar" | sha256sum -c -
fi
[ "${2:-}" != --fetch ] || exit 0
rm -rf "$DIR/src"
mkdir "$DIR/src"
tar -xzf "$tar" -C "$DIR/src" --strip-components=1
# What Ranix changes. change FILE TIMES PROGRAM: awk's program counts in n what it changed.
change()
{
	f=$DIR/src/src/nvidia/src/kernel/$1
	awk "$3 { print } END { exit n != $2 }" "$f" >"$f.new" || { echo "$f: not the source this was written for" >&2; exit 1; }
	mv "$f.new" "$f"
}
# Ranix maps system memory write-back only, so the card has to look in the caches at
# every access. The core sees to that when it finds itself in a virtual machine, and
# lets the card pass them by on a real one: here it is the first always.
change platform/chipset/chipset_pcie.c 1 '
	/Disable NOSNOOP bit for Passthrough/ { near = 4 }
	near-- > 0 && sub(/if \(IS_PASSTHRU\(pGpu\)\)/, "if (NV_TRUE) /* Ranix: always */") { n++ }'
# A window into the card's memory is about to be taken back and given to another
# buffer: programs that still have it mapped lose it first (nv_window_gone, mem.c).
# With one window over all the memory none ever is. The driver asks the core not to make
# it, and hears what the core did (nv_window_kind).
change gpu/bus/arch/maxwell/kern_bus_gm107.c 4 '
	/^#include "gpu\/bus\/kern_bus.h"/ { print; print "#include \"gpu_mgr/gpu_mgr.h\""; print "void nv_window_gone(NvU64 start, NvU64 size);   /* Ranix */"; print "void nv_window_kind(NvU64 fb, NvBool whole);"; n++; next }
	/^    kbusPatchBar1Pdb_HAL\(pGpu, pKernelBus\);/ { print "    nv_window_kind(gpumgrGetGpuPhysFbAddr(pGpu), pKernelBus->bar1[gfid].bStaticBar1Enabled);"; n++ }
	/dmaFreeMapping_HAL\(pGpu, pDma, pVAS, virtRange.start, / { print "    nv_window_gone(gpumgrGetGpuPhysFbAddr(pGpu) + virtRange.start, virtRange.size);"; n++ }
	/dmaFreeMapping_HAL\(pGpu, pDma, pVAS, memArea.pRanges\[0\].start, / { print "        nv_window_gone(gpumgrGetGpuPhysFbAddr(pGpu) + memArea.pRanges[0].start, memArea.pRanges[0].size);"; n++ }'
# The control words of several channels share a page there, whoever has them. Programs
# keep theirs in memory of their own since Volta; the old way is not offered.
change gpu/fifo/arch/turing/kernel_channel_tu102.c 1 '
	/^kchannelMapUserD_TU102/ { in_map = 1 }
	in_map && /if \(userBase == pGpu->busInfo.gpuPhysAddr\)/ { print "    if (privLevel < RS_PRIV_LEVEL_KERNEL) return NV_ERR_NOT_SUPPORTED;   /* Ranix */"; print ""; in_map = 0; n++ }'
# A window in several pieces cannot be mapped through /dev/dri, where only its first
# address is known: there it is an error.
change ../../arch/nvalloc/unix/src/os.c 1 '
	/_osAddMappingContext\(&tNvamc, &offset\)/ { near = 8 }
	near-- > 0 && sub(/if \(status == NV_ERR_NOT_SUPPORTED\)/, "if (status == NV_ERR_NOT_SUPPORTED \\&\\& memArea.numRanges == 1) /* Ranix */") { n++ }'
for part in nvidia nvidia-modeset; do
	make -C "$DIR/src/src/$part" TARGET_OS=Linux TARGET_ARCH=x86_64 -j"${JOBS:-8}" >"$DIR/build.log" 2>&1 || { tail -n 20 "$DIR/build.log"; exit 1; }
done
ln -sf src/src/nvidia/_out/Linux_x86_64/nv-kernel.o "$DIR/nv-kernel.o"
# the two share names of their own; only what the system calls is seen from outside
objcopy -w --keep-global-symbol='nvKms*' "$DIR/src/src/nvidia-modeset/_out/Linux_x86_64/nv-modeset-kernel.o" "$DIR/nv-modeset-kernel.o"
echo "$VERSION" >"$DIR/version"
echo "$DIR/nv-kernel.o"
