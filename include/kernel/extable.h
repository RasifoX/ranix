/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_EXTABLE_H
#define KERNEL_EXTABLE_H

#include <uapi/types.h>

/* Exception-fixup table: a kernel access annotated with _ASM_EXTABLE recovers
 * from a fault by branching to its fixup instead of panicking. Entries hold
 * absolute addresses (the kernel is linked at a fixed VA, never relocated). */
struct ex_entry {
	unsigned long insn;
	unsigned long fixup;
};

/* entries are two unsigned longs: the directive of a long's width */
#if __SIZEOF_LONG__ == 8
#define _EX_WORD "  .quad "
#define _EX_ALIGN "8"
#else
#define _EX_WORD "  .long "
#define _EX_ALIGN "4"
#endif
#define _ASM_EXTABLE(insn, fixup)            \
	"  .pushsection .__ex_table, \"a\"\n"    \
	"  .balign " _EX_ALIGN "\n"              \
	_EX_WORD insn "\n"                       \
	_EX_WORD fixup "\n"                      \
	"  .popsection\n"

unsigned long search_extable(unsigned long pc);

extern struct ex_entry __start___ex_table[], __stop___ex_table[];   /* linker script */

#endif
