#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# Builds one module for the kernel this directory belongs to (docs/MODULES.md):
#   ranix-module.sh OUT.ko FILE.c|FILE.S|FILE.o ... [-- compiler options]
# CC and LD name other tools than clang and ld.lld.
set -eu
export LC_ALL=C
kit=$(cd "$(dirname "$0")" && pwd)
[ $# -ge 2 ] || { sed -n 's/^# *//; 5,6p' "$0" >&2; exit 2; }
CC=${CC:-clang}
LD=${LD:-ld.lld}
out=$1
shift
files=
while [ $# -gt 0 ] && [ "$1" != -- ]; do
	case $1 in *[[:space:]]*) echo "$1: a file's name cannot have a space here" >&2; exit 2 ;; esac
	files="$files $1"
	shift
done
[ $# = 0 ] || shift
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
flags=$(cat "$kit/cflags")
# the kernel is built with clang; gcc takes the same options but for these two
"$CC" --version | grep -q clang || flags=$(grep -v -e '^--target=' -e '^-Werror=frame-larger-than$' "$kit/cflags")
objs=
n=0
for f in $files; do
	case $f in
	*.o) objs="$objs $f"; continue ;;
	esac
	n=$((n + 1))
	# shellcheck disable=SC2086
	"$CC" $flags -Werror=implicit-function-declaration -DMODULE_BUILD_ID="\"$(cat "$kit/build-id")\"" \
		-I"$kit/include" -I"$kit/drivers" -I"$kit" -I"$(echo "$kit"/arch/*/include)" \
		"$@" -c "$f" -o "$tmp/$n.o"
	objs="$objs $tmp/$n.o"
done
# shellcheck disable=SC2086
"$LD" -r -S -T "$kit/module.lds" $objs -o "$tmp/module"
# better said here than by the kernel
nm=$(command -v llvm-nm || command -v nm)
"$nm" "$tmp/module" | sed -n 's/^ *U //p' | sort -u >"$tmp/wanted"
missing=$(sort -u "$kit/exports" | comm -13 - "$tmp/wanted")
[ -z "$missing" ] || { echo "$out: the kernel does not export:" $missing >&2; exit 1; }
cp "$tmp/module" "$out"
