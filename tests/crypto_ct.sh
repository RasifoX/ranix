#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
#
# crypto_ct.sh: no branch and no memory index of kernel/lib's cryptography depends
# on a secret (valgrind's memcheck, secrets marked undefined), for the compilers
# at hand, at -O2 and -O3, with 128-bit integers and without. VALGRIND: the
# program, VALGRIND_CFLAGS: where its header is. Without valgrind: skipped.
V=${VALGRIND:-valgrind}; D=${TMPDIR:-/tmp}/crypto_ct.$$; mkdir -p "$D" || exit 1
trap 'rm -rf "$D"' EXIT
command -v "$V" >/dev/null 2>&1 || { echo "crypto_ct: skipped, no valgrind"; exit 0; }
S="kernel/lib/chacha20.c kernel/lib/poly1305.c kernel/lib/chacha20poly1305.c kernel/lib/blake2s.c kernel/lib/curve25519.c"
one() {  # name compiler options...: build it and run it
	n=$1; shift
	"$@" -std=gnu11 -static -gdwarf-4 -DHOST_TEST $VALGRIND_CFLAGS -I. -Iinclude tests/host_crypto_ct.c $S -o "$D/$n" || { echo "FAIL: $n does not build"; echo x >> "$D/bad"; return; }
	"$V" -q "$D/$n" > "$D/$n.log" 2>&1; r=$?
	"$V" -q "$D/$n" leak > /dev/null 2>&1; l=$?
	if [ $r = 9 ]; then echo "FAIL: $n depends on a secret"
	elif [ $r != 0 ]; then echo "FAIL: $n did not run, status $r"
	elif [ $l != 9 ]; then echo "FAIL: $n: a branch on a secret was not seen, status $l"
	else echo "crypto_ct: $n ok"; return; fi
	sed -n '/-- the secrets --/,$p' "$D/$n.log" | head -30; echo x >> "$D/bad"
}
for cc in cc clang; do
	command -v $cc >/dev/null 2>&1 || continue
	for o in O2 O3; do
		one $cc-$o $cc -$o &
		one $cc-$o-32 $cc -$o -U__SIZEOF_INT128__ &
	done
done
wait
[ ! -e "$D/bad" ]
