/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_LOOK_H
#define KERNEL_LOOK_H

/* Reading a shared structure without its lock, and freeing what was in it.
 *
 *	look_begin();
 *	x = __atomic_load_n(&shared, __ATOMIC_ACQUIRE);
 *	... use x; take a hold on it to keep it ...
 *	look_end();
 *
 * A look writes nothing another CPU reads. It is short: no sleep, no call that may
 * give the CPU up, task context only, not one in another. Who takes x out of the
 * structure (under its lock) hands it to kfree_after_looks: the memory is given back
 * when every look that could have found x is over (kernel/look.c says how). */

#include <uapi/types.h>
#include <kernel/proc.h>

static inline void look_begin(void)
{
	__atomic_store_n(&task_current()->looking, 1, __ATOMIC_RELAXED);
	__atomic_signal_fence(__ATOMIC_SEQ_CST);   /* only this CPU's tick asks */
}

static inline void look_end(void)
{
	__atomic_signal_fence(__ATOMIC_SEQ_CST);
	__atomic_store_n(&task_current()->looking, 0, __ATOMIC_RELAXED);
}

/* p, from kmalloc and out of the structure already. A look may still read it, but for
 * its first word, which links what waits. From a task or an interrupt. */
void kfree_after_looks(void *p);

void look_switched(void);   /* the scheduler: this CPU's task is in no look */
void look_tick(void);       /* every CPU's tick */

#endif
