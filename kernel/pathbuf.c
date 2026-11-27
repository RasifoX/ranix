/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* PATH_MAX buffers for system calls (include/kernel/pathbuf.h). Freed ones wait
 * here, up to PATHBUF_CACHE, for the next call: a path lookup is the commonest
 * thing a system call does, and a fresh 4 KB allocation for each made stat()
 * 2.65 -> 2.92 us. As Linux's names_cache. */

#include <kernel/pathbuf.h>
#include <kernel/sync.h>

#define PATHBUF_CACHE 32

static char *cache[PATHBUF_CACHE];
static int ncache;
static spinlock_t cache_lock = SPINLOCK_INIT;

char *pathbuf_get(void)
{
	char *p = NULL;
	uint64_t f = spin_lock_irq(&cache_lock);
	if (ncache) p = cache[--ncache];
	spin_unlock_irq(&cache_lock, f);
	return p ? p : kmalloc_buf(PATH_MAX);
}

void pathbuf_release(char *p)
{
	if (!p) return;
	uint64_t f = spin_lock_irq(&cache_lock);
	if (ncache < PATHBUF_CACHE) { cache[ncache++] = p; p = NULL; }
	spin_unlock_irq(&cache_lock, f);
	kfree(p);
}
