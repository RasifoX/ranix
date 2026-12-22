/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef HEAP_H
#define HEAP_H

#include <uapi/types.h>

void heap_init(void);
void heap_trace_init(void);   /* after the command line: ranix.test_hooks or ranix.kfree_trace keep kfree's deep trail */
void heap_test_selflink(void);   /* test kernels: PR_RANIX_TEST_HOOK 32 (kernel/mm/heap.c) */
void *kmalloc(size_t size);
void *kmalloc_buf(size_t size);   /* not zeroed: a buffer filled before it is read (paths) */
void kfree(void *ptr);
size_t kmalloc_footprint(size_t size);   /* heap bytes one kmalloc(size) takes (its class or pages) */
int  kmem_is_block(const void *ptr);              /* a live block of this heap */
int  kmem_last_free(const void *ptr, void *by[3]);  /* who freed it last (3 frames), 0: unknown */
extern uint64_t heap_bad_frees;   /* kfree of a block that is not a live one ("kfree bad ptr") */
int  kmt_report(char *buf, size_t sz);   /* /proc/kmalloc_sites, live blocks by caller (ranix.kmtrack) */

/* What kmalloc gave out and has not got back, in bytes as the allocator counts them:
 * the class's chunk, the large block's pages. A leak test watches it go back to
 * where it started. The classes' pages far above slab_bytes: free memory held by
 * pages still in use. */
struct heap_stat { uint64_t blocks, bytes, slab_bytes, slab_pages; };
void heap_stat(struct heap_stat *s);

#endif
