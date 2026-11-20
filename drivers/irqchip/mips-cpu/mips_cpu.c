/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The MIPS CPU's own interrupt lines (Cause.IP0-7) and its CP0 timer
 * (Count/Compare on IP7): the irqchip and clock every MIPS32 board has.
 * Lines 2-6 are the board's; line 7 the timer. */
#include <drivers/irqchip/irqchip.h>
#include <drivers/irqchip/mips_cpu.h>
#include <kernel/irq.h>
#include <kernel/tick.h>
#include <kernel/time.h>
#include <kernel/hal.h>
#include <asm/cp0.h>
#include <asm/cpu.h>

static uint32_t period, slow;

void irqchip_init(uint64_t a, uint64_t b) { (void)a; (void)b; }
void irqchip_secondary_init(uint64_t b) { (void)b; }

void irqchip_enable_irq(uint32_t irq)
{
	if (irq < 8) write_c0(12, read_c0(12) | (1u << (8 + irq)));
}

void irqchip_mask_unhandled(uint32_t irq)
{
	if (irq < 8) write_c0(12, read_c0(12) & ~(1u << (8 + irq)));
}

/* pending: Cause.IP & Status.IM, as mips_trap read them */
void irq_dispatch(uint32_t pending)
{
	for (uint32_t i = 8; i-- > 0; )
		if (pending & (1u << i)) irq_handle(i);
}

void arch_timer_reprogram(void) { }

void arch_tick_slow(int s) { slow = s; }

void mips_timer_handler(void)
{
	uint32_t p = period * (slow ? TICK_SLOW : 1);
	uint32_t next = read_c0(11) + p;
	uint32_t now = read_c0(9);
	if ((int32_t)(next - now) <= 0) next = now + p;   /* fell behind: no burst */
	write_c0(11, next);                                /* also acknowledges IP7 */
	tick_notify();
	hrtimer_run(mono_ns());
}

void mips_timer_init(uint32_t hz)
{
	period = mips_count_hz / hz;
	irq_register(7, mips_timer_handler);
	write_c0(11, read_c0(9) + period);
	irqchip_enable_irq(7);
}
