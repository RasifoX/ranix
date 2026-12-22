/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_ARCH_TIMER_H
#define ASM_ARCH_TIMER_H

/* The generic timer's registers, for drivers/irqchip/arm-timer: the counter and
 * the virtual timer of this CPU. */

#include <uapi/types.h>

static inline uint64_t arch_timer_freq(void)
{
	uint64_t v;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
	return v;
}

static inline uint64_t arch_timer_count(void)
{
	uint64_t v;
	__asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
	return v;
}

/* the counter value the timer fires at */
static inline void arch_timer_set(uint64_t at)
{
	__asm__ volatile("msr cntv_cval_el0, %0; isb" :: "r"(at));
}

static inline void arch_timer_enable(void)
{
	__asm__ volatile("msr cntv_ctl_el0, %0" :: "r"((uint64_t)1));
}

/* user mode may read both counters (CNTKCTL_EL1.EL0VCTEN | EL0PCTEN) */
static inline void arch_timer_user_counter(void)
{
	uint64_t v;
	__asm__ volatile("mrs %0, cntkctl_el1" : "=r"(v));
	v |= (1u << 0) | (1u << 1);
	__asm__ volatile("msr cntkctl_el1, %0; isb" :: "r"(v));
}

#endif
