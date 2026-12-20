/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The MIPS CPU's own interrupt lines (Cause.IP0-7) and its CP0 timer
 * (Count/Compare on IP7): the irqchip and clock every MIPS32 board has.
 * Lines 2-6 are the board's; line 7 the timer.
 *
 * The timer is a one-shot, as on x86 and arm64: Compare is set for whichever
 * comes first, the next tick (kept at absolute counts, no drift) or the
 * earliest fine wakeup (hrtimer_next). With a 1 kHz periodic Compare, a 1 ms
 * futex wait or nanosleep ended on the tick after its end: about 1 ms late
 * (980 us median on Malta, 976 us on the modem), where Linux's tickless
 * timer is some tens of us. */
#include <drivers/irqchip/irqchip.h>
#include <drivers/irqchip/mips_cpu.h>
#include <kernel/irq.h>
#include <kernel/tick.h>
#include <kernel/time.h>
#include <kernel/hal.h>
#include <asm/cp0.h>
#include <asm/cpu.h>

static uint32_t period, slow;
static uint64_t tick_due;   /* the next tick, in arch_counter() counts (one CPU) */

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

static uint64_t ns_to_cnt(uint64_t ns)   /* rounded up: never before the instant */
{
	uint64_t hz = mips_count_hz;
	return ns / 1000000000ULL * hz + ((ns % 1000000000ULL) * hz + 999999999ULL) / 1000000000ULL;
}

/* Compare to the count `at` (64-bit, arch_counter's). Compare matches the low
 * 32 bits once: one set in the past fires only after Count wraps (21 s at
 * 200 MHz), so it is read back as Linux's mips_next_event does, and moved on
 * until it is still ahead. */
static void compare_set(uint64_t at)
{
	uint64_t f = irq_save();
	uint32_t min = mips_count_hz / 500000;   /* 2 us: not sooner than it can be taken */
	uint64_t now = arch_counter();
	uint64_t d = at > now ? at - now : 0;
	if (d < min) d = min;
	if (d > 0x7FFFFFFFULL) d = 0x7FFFFFFFULL;
	for (;;) {
		uint32_t c = read_c0(9) + (uint32_t)d;
		write_c0(11, c);                      /* also acknowledges IP7 */
		if ((int32_t)(c - read_c0(9)) > 0) break;
		d += min;
	}
	irq_restore(f);
}

void arch_timer_reprogram(void)
{
	uint64_t at = tick_due;
	uint64_t hr = hrtimer_program_at(mono_ns());
	if (hr != ~0ULL) { uint64_t h = ns_to_cnt(hr); if (h < at) at = h; }
	compare_set(at);
}

void arch_tick_slow(int s)
{
	slow = s;
	tick_due = arch_counter() + (uint64_t)period * (slow ? TICK_SLOW : 1);   /* the next tick moves */
	arch_timer_reprogram();
}

void mips_timer_handler(void)
{
	uint64_t p = (uint64_t)period * (slow ? TICK_SLOW : 1);
	uint64_t now = arch_counter();
	if (now + mips_count_hz / 50000 >= tick_due) {   /* the tick (a few us early is the tick, 20 us) */
		tick_due += p;
		if (tick_due <= now) tick_due = now + p;      /* fell behind: no burst */
		tick_notify();
	}
	hrtimer_run(mono_ns());
	arch_timer_reprogram();
}

void mips_timer_init(uint32_t hz)
{
	period = mips_count_hz / hz;
	irq_register(7, mips_timer_handler, "timer");
	tick_due = arch_counter() + period;
	hrtimer_on = 1;
	arch_timer_reprogram();
	irqchip_enable_irq(7);
}
