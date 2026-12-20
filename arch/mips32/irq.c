/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The CPU's interrupt enable, Status.IE. MIPS32 release 1 (the BMIPS4350 has
 * no di/ei): read, clear, write. An interrupt between the two returns with
 * Status as it found it, so the sequence is safe on one CPU. */
#include <kernel/irq.h>
#include <kernel/hal.h>
#include <asm/cp0.h>

void irq_enable(void)  { write_c0(12, read_c0(12) | ST_IE); }
void irq_disable(void) { write_c0(12, read_c0(12) & ~ST_IE); }

uint64_t irq_save(void)
{
	uint32_t s = read_c0(12);
	write_c0(12, s & ~ST_IE);
	return s & ST_IE;
}

int irq_enabled(void)
{
	uint32_t s = read_c0(12);
	return (s & ST_IE) && !(s & (ST_EXL | ST_ERL));
}

void irq_restore(uint64_t flags)
{
	if (flags & ST_IE) irq_enable();
}
