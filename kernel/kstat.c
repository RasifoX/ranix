/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Per-CPU event counters (include/kernel/kstat.h). Each CPU writes only its
 * own row, so a count is a plain increment; readers add the rows up. */
#include <kernel/kstat.h>
#include <kernel/hal.h>
#include <kernel/percpu.h>
#include <kernel/smp.h>

static DEFINE_PER_CPU(uint64_t [KSTAT_NR], counts);

static const struct { const char *row, *desc; } rows[KSTAT_ROWS] = {
	[KSTAT_NMI] = { "NMI", "Non-maskable interrupts" },
	[KSTAT_LOC] = { "LOC", "Local timer interrupts" },
	[KSTAT_RES] = { "RES", "Rescheduling interrupts" },
	[KSTAT_CAL] = { "CAL", "Function call interrupts" },
	[KSTAT_TLB] = { "TLB", "TLB shootdowns" },
};

void kstat_inc(int ev)
{
	if (ev < 0 || ev >= KSTAT_NR || !arch_get_cpu_ctx()) return;
	uint64_t *n = &(*this_cpu_ptr(&counts))[ev];
	__atomic_store_n(n, *n + 1, __ATOMIC_RELAXED);
}

uint64_t kstat_cpu(int ev, int cpu)
{
	if (ev < 0 || ev >= KSTAT_NR || !percpu_present(cpu)) return 0;
	return __atomic_load_n(&per_cpu(counts, cpu)[ev], __ATOMIC_RELAXED);
}

uint64_t kstat_sum(int ev)
{
	uint64_t s = 0;
	for (int c = 0; c < smp_ncpus; c++) s += kstat_cpu(ev, c);
	return s;
}

const char *kstat_row(int ev)      { return ev >= 0 && ev < KSTAT_ROWS ? rows[ev].row : NULL; }
const char *kstat_row_desc(int ev) { return ev >= 0 && ev < KSTAT_ROWS ? rows[ev].desc : NULL; }
