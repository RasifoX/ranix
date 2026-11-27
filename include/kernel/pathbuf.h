/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_PATHBUF_H
#define KERNEL_PATHBUF_H

/* A PATH_MAX buffer from the heap, freed when it goes out of scope, on every
 * return. On the stack 4 KB a path took a quarter of a 16 KB kernel stack,
 * twice in some calls (sys_mount 8.3 KB ran it off its end under an interrupt,
 * 11-27); Linux keeps names off the stack the same way (names_cache).
 *
 *   PATHBUF(kp);
 *   if (!kp) return -ENOMEM;
 *
 * sizeof(kp) is a pointer's: use PATH_MAX. */

#include <uapi/limits.h>
#include <kernel/mm/heap.h>

/* PATH_MAX buffers come from a small cache of freed ones (kernel/pathbuf.c):
 * a fresh 4 KB allocation each time made stat() 8% slower */
char *pathbuf_get(void);
void  pathbuf_release(char *p);
static inline void pathbuf_put(char **p) { pathbuf_release(*p); }
static inline void kbuf_put(char **p) { kfree(*p); }

#define PATHBUF(name) char *name __attribute__((cleanup(pathbuf_put))) = pathbuf_get()
static inline void kptr_put(void *pp) { kfree(*(void **)pp); }
/* an array of n type, from the heap, freed with its scope; NULL if n is 0 */
#define KARRAY(type, name, n) type *name __attribute__((cleanup(kptr_put))) = \
	((n) ? (type *)kmalloc_buf(sizeof(type) * (size_t)(n)) : NULL)
/* any other large scratch buffer, from the heap (a copy loop's 4 KB) */
#define KBUF(name, n) char *name __attribute__((cleanup(kbuf_put))) = kmalloc_buf(n)

#endif
