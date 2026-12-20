/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The kernel's event counters, per CPU, as Linux's kernel_stat and irq_stat
 * keep them: the interrupts that are no device's (the local timer, the
 * reschedule and function-call IPIs, TLB shootdowns, NMIs), the scheduler's
 * context switches and the tasks created. Each source counts its own entry
 * (kstat_inc); /proc/interrupts shows the first KSTAT_ROWS as its named rows
 * and /proc/stat sums them into intr, ctxt and processes. Device interrupts
 * are counted by irq_handle (kernel/irq.c), under the name their driver
 * registered. */
#ifndef KERNEL_KSTAT_H
#define KERNEL_KSTAT_H

#include <uapi/types.h>

enum {
	KSTAT_NMI,    /* Non-maskable interrupts */
	KSTAT_LOC,    /* Local timer interrupts */
	KSTAT_RES,    /* Rescheduling interrupts */
	KSTAT_CAL,    /* Function call interrupts (membarrier) */
	KSTAT_TLB,    /* TLB shootdowns */
	KSTAT_ROWS,   /* the above: /proc/interrupts rows and part of intr */
	KSTAT_CTXT = KSTAT_ROWS,   /* context switches */
	KSTAT_FORKS,               /* tasks created (threads too) */
	KSTAT_NR
};

void        kstat_inc(int ev);              /* this CPU's count; any context */
uint64_t    kstat_cpu(int ev, int cpu);
uint64_t    kstat_sum(int ev);
const char *kstat_row(int ev);              /* "LOC"; NULL past the rows */
const char *kstat_row_desc(int ev);         /* "Local timer interrupts" */

#endif
