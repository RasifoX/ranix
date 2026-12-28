#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# What is needed to build a module for one kernel, without its source tree: headers,
# compiler options, the kernel's identity and the names it exports (docs/MODULES.md).
#   module-kit.sh ARCH BUILD_DIR KIT_DIR     run by "make module-kit"; CC, CFLAGS from there
set -eu
export LC_ALL=C
arch=$1 build=$2 kit=$3
nm=${NM:-llvm-nm}
id=$(sed -n 's/^const char ranix_build_id\[\] = "\([0-9a-f]*\)";/\1/p' "$build/ksyms_gen.c")
[ ${#id} = 64 ] || { echo "module-kit.sh: this kernel was built without CONFIG_MODULE_LOAD" >&2; exit 1; }
rm -rf "$kit"
mkdir -p "$kit"
find include drivers "arch/$arch/include" -name '*.h' | tar cf - -T - | tar xf - -C "$kit"
cp scripts/module-kit/ranix-module.sh scripts/module-kit/module.lds LICENSE "$kit"
mkdir "$kit/example"
cp tests/module/rxtest.c "$kit/example"
if [ "$arch" = x86_64 ]; then
	cp -r drivers/gpu/nvidia/rm "$kit/nvidia"
	cp scripts/nvidia-core.sh scripts/module-kit/nvidia-module.sh scripts/module-kit/ranix-nvidia "$kit"
fi
echo "$id" >"$kit/build-id"
"$nm" "$build/ranix.stage1.elf" | sed -n 's/.* __export_//p' | sort >"$kit/exports"
[ -s "$kit/exports" ] || { echo "module-kit.sh: no exported names in the kernel" >&2; exit 1; }
# the kernel's own options, but for the places of headers and dependency files
for f in ${CC#* } $CFLAGS -fno-pic; do case $f in -I*|-MMD|-MP) ;; *) echo "$f" ;; esac; done >"$kit/cflags"
echo "$kit: $(wc -l <"$kit/exports") exported names, kernel $id"
