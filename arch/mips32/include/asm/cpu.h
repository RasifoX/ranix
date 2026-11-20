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

#endif
