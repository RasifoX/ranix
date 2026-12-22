/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_CP0_H
#define ASM_CP0_H

/* Coprocessor 0: the MIPS system registers the kernel reads and writes */
#define CP0_INDEX     0
#define CP0_RANDOM    1
#define CP0_ENTRYLO0  2
#define CP0_ENTRYLO1  3
#define CP0_CONTEXT   4
#define CP0_PAGEMASK  5
#define CP0_WIRED     6
#define CP0_BADVADDR  8
#define CP0_COUNT     9
#define CP0_ENTRYHI   10
#define CP0_COMPARE   11
#define CP0_STATUS    12
#define CP0_CAUSE     13
#define CP0_EPC       14
#define CP0_PRID      15
#define CP0_CONFIG    16

/* The status bits have no u suffix: the assembly files use them, and the assembler does not take one */
#define ST_IE    0x00000001
#define ST_EXL   0x00000002
#define ST_ERL   0x00000004
#define ST_KSU_U 0x00000010
#define ST_IM    0x0000ff00
#define ST_BEV   0x00400000
#define ST_CU0   0x10000000

#define CAUSE_EXC(c) (((c) >> 2) & 0x1f)
#define CAUSE_IP(c)  (((c) >> 8) & 0xff)
#define CAUSE_BD     0x80000000u

#define EXC_INT   0
#define EXC_MOD   1
#define EXC_TLBL  2
#define EXC_TLBS  3
#define EXC_ADEL  4
#define EXC_ADES  5
#define EXC_SYS   8
#define EXC_BP    9
#define EXC_RI   10
#define EXC_CPU  11
#define EXC_OV   12
#define EXC_TR   13

#ifndef __ASSEMBLER__
#define read_c0(reg) ({ uint32_t __v; __asm__ volatile("mfc0 %0, $" #reg : "=r"(__v)); __v; })
#define write_c0(reg, v) __asm__ volatile("mtc0 %0, $" #reg "\n\tehb" :: "r"((uint32_t)(v)) : "memory")
#endif

#endif
