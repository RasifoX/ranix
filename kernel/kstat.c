/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Per-CPU event counters (include/kernel/kstat.h). Each CPU writes only its
 * own row, so a count is a plain increment; readers add the rows up. */
#include <kernel/kstat.h>
#include <kernel/hal.h>
#include <kernel/smp.h>

static uint64_t counts[MAX_CPUS][KSTAT_NR];

static const struct { const char *row, *desc; } rows[KSTAT_ROWS] = {
	[KSTAT_NMI] = { "NMI", "Non-maskable interrupts" },
	[KSTAT_LOC] = { "LOC", "Local timer interrupts" },
	[KSTAT_RES] = { "RES", "Rescheduling interrupts" },
	[KSTAT_CAL] = { "CAL", "Function call interrupts" },
	[KSTAT_TLB] = { "TLB", "TLB shootdowns" },
};

void kstat_inc(int ev)
{
	cpu_context_t *c = arch_get_cpu_ctx();
	uint64_t cpu = c ? c->cpu_id : 0;
	if (ev < 0 || ev >= KSTAT_NR || cpu >= MAX_CPUS) return;
	__atomic_store_n(&counts[cpu][ev], counts[cpu][ev] + 1, __ATOMIC_RELAXED);
}

uint64_t kstat_cpu(int ev, int cpu)
{
	if (ev < 0 || ev >= KSTAT_NR || cpu < 0 || cpu >= MAX_CPUS) return 0;
	return __atomic_load_n(&counts[cpu][ev], __ATOMIC_RELAXED);
}

uint64_t kstat_sum(int ev)
{
	uint64_t s = 0;
	for (int c = 0; c < MAX_CPUS; c++) s += kstat_cpu(ev, c);
	return s;
}

const char *kstat_row(int ev)      { return ev >= 0 && ev < KSTAT_ROWS ? rows[ev].row : NULL; }
const char *kstat_row_desc(int ev) { return ev >= 0 && ev < KSTAT_ROWS ? rows[ev].desc : NULL; }
