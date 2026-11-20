/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_CPU_H
#define ASM_CPU_H

/* mips32 arch-internal interfaces */
#include <uapi/types.h>

/* CP0 Count rate, set by the board (half the pipeline clock on these cores) */
extern uint32_t mips_count_hz;
/* a0..a3 as the loader handed them to _start (boot.S) */
extern uint32_t mips_boot_args[4];
/* the vector code copied to 0x80000000 and 0x80000180 (exceptions_asm.S) */
extern char mips_tlb_refill[], mips_tlb_refill_end[];
extern char mips_gen_vector[], mips_gen_vector_end[];

/* caches whose way is larger than a page (cpu.c): all views made consistent
 * with memory where a page changes hands */
extern int mips_cache_aliases;
void mips_cache_sync_all(void);
/* one user page at va (physical pa) made consistent: its user-colour lines and
 * the kernel's view written back and dropped; exec: its I-cache lines too */
void mips_cache_user_page(uint32_t va, uint64_t pa, int exec);

#endif
