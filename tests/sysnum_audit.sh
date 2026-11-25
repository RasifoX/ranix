#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
#
# Every system call number an ABI defines has a case that answers it. A number
# defined in arch/<arch>/include/asm/context.h (SYS_ARCH_*, and mips's O32_*)
# with no case came back ENOSYS: mips o32 had fourteen (readlink, creat, ...),
# and `ls -l` on the modem could not read a symlink. A define is answered when
# kernel/ or its arch names it in a case, a table slot or a comparison, or when
# another answered define has the same number (an alias). A define with no
# number of its own says so: "unnumbered" in its comment.
# Prints the missing ones per arch; exit 1 if any.
cd "$(dirname "$0")/.." || exit 2
fail=0
tmp=${TMPDIR:-/tmp}/sysnum_audit.$$
for ctx in arch/*/include/asm/context.h; do
	a=${ctx#arch/}; a=${a%%/*}
	src=$(find kernel arch/"$a" include -name '*.[ch]')
	grep -E '^#define (SYS_ARCH_|O32_)[A-Z0-9_]+[[:space:]]+[0-9]+' "$ctx" | grep -v unnumbered |
	awk '{print $2, $3}' | while read -r name num; do
		if grep -qE "case +$name\b|\[$name\]|[=!]= *$name\b" $src; then
			echo "ok $name $num"
		else
			echo "no $name $num"
		fi
	done > "$tmp"
	[ -s "$tmp" ] || continue
	nums_ok=$(awk '$1=="ok"{print $3}' "$tmp" | sort -u)
	missing=$(awk '$1=="no"{print $2, $3}' "$tmp" | while read -r name num; do
		echo "$nums_ok" | grep -qx "$num" || printf '%s(%s) ' "$name" "$num"
	done)
	if [ -n "$missing" ]; then
		echo "sysnum_audit: $a: no case for $missing"
		fail=1
	else
		echo "sysnum_audit: $a: OK"
	fi
done
rm -f "$tmp"
exit $fail
