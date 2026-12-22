/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The copies of the per-CPU section (include/kernel/percpu.h). */
#include <kernel/percpu.h>
#include <kernel/mm/pages.h>

uintptr_t percpu_off[CONFIG_MAX_CPUS];

int percpu_add(int cpu)
{
	if (cpu <= 0 || cpu >= CONFIG_MAX_CPUS) return -1;
	if (percpu_off[cpu]) return 0;   /* the id's first taker never started: untouched */
	char *v = pages_zalloc((size_t)(__percpu_end - __percpu_start));
	if (!v) return -1;
	percpu_off[cpu] = (uintptr_t)v - (uintptr_t)__percpu_start;
	return 0;
}
