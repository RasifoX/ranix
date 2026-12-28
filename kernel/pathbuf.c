/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* PATH_MAX buffers for system calls (include/kernel/pathbuf.h). Freed ones wait
 * here, up to PATHBUF_CACHE on each CPU, for the next call: a path lookup is the
 * commonest thing a system call does, and it takes two of them. As Linux's
 * names_cache. A CPU's own are touched with IRQs off and need no lock. */

#include <kernel/pathbuf.h>
#include <kernel/sync.h>
#include <kernel/percpu.h>
#include <kernel/irq.h>

#define PATHBUF_CACHE 4

static DEFINE_PER_CPU(struct { char *buf[PATHBUF_CACHE]; int n; }, cache);

char *pathbuf_get(void)
{
	char *p = NULL;
	uint64_t f = irq_save();
	__typeof__(this_cpu_ptr(&cache)) c = this_cpu_ptr(&cache);
	if (c->n) p = c->buf[--c->n];
	irq_restore(f);
	return p ? p : kmalloc_buf(PATH_MAX);
}

void pathbuf_release(char *p)
{
	if (!p) return;
	uint64_t f = irq_save();
	__typeof__(this_cpu_ptr(&cache)) c = this_cpu_ptr(&cache);
	if (c->n < PATHBUF_CACHE) { c->buf[c->n++] = p; p = NULL; }
	irq_restore(f);
	kfree(p);
}
