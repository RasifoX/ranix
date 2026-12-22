/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_ARCH_GICV3_H
#define ASM_ARCH_GICV3_H

/* The CPU interface of a GICv3, for drivers/irqchip/gicv3: this CPU's ICC_*_EL1
 * registers, by number because armv8-a's assembler does not know their names. */

#include <uapi/types.h>
#include <asm/cpu.h>

/* This CPU takes interrupts of group 1. -1: something above EL1 keeps the registers. */
static inline int gic_cpu_enable(void)
{
	uint64_t v;
	__asm__ volatile("mrs %0, s3_0_c12_c12_5" : "=r"(v));                    /* ICC_SRE_EL1 */
	__asm__ volatile("msr s3_0_c12_c12_5, %0; isb" :: "r"(v | 1));
	__asm__ volatile("mrs %0, s3_0_c12_c12_5" : "=r"(v));
	if (!(v & 1)) return -1;
	__asm__ volatile("msr s3_0_c4_c6_0, %0" :: "r"((uint64_t)0xF0));         /* ICC_PMR_EL1 */
	__asm__ volatile("mrs %0, s3_0_c12_c12_4" : "=r"(v));                    /* ICC_CTLR_EL1 */
	__asm__ volatile("msr s3_0_c12_c12_4, %0" :: "r"(v & ~2UL));             /* the end is one step */
	__asm__ volatile("msr s3_0_c12_c12_7, %0; isb" :: "r"((uint64_t)1));     /* ICC_IGRPEN1_EL1 */
	return 0;
}

/* The interrupt to handle now, active from here to its end; 1020 to 1023: none */
static inline uint32_t gic_cpu_ack(void)
{
	uint64_t v;
	__asm__ volatile("mrs %0, s3_0_c12_c12_0; dsb sy" : "=r"(v));            /* ICC_IAR1_EL1 */
	return (uint32_t)v;
}

static inline void gic_cpu_end(uint32_t irq)
{
	__asm__ volatile("msr s3_0_c12_c12_1, %0; isb" :: "r"((uint64_t)irq));   /* ICC_EOIR1_EL1 */
}

/* Interrupt n, 0 to 15, on the CPU with that affinity (asm/cpu.h). The register takes
 * a list of CPUs that differ in the last four bits. */
static inline void gic_cpu_send(uint64_t affinity, uint32_t n)
{
	uint64_t a0 = affinity & 0xFF, a1 = affinity >> 8 & 0xFF, a2 = affinity >> 16 & 0xFF, a3 = affinity >> 32 & 0xFF;
	uint64_t v = a3 << 48 | (a0 >> 4) << 44 | a2 << 32 | (uint64_t)n << 24 | a1 << 16 | 1UL << (a0 & 15);
	__asm__ volatile("msr s3_0_c12_c11_5, %0; isb" :: "r"(v));               /* ICC_SGI1R_EL1 */
}

#endif
