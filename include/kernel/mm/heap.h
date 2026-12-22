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
extern uint64_t heap_bad_frees;
int  kmt_report(char *buf, size_t sz);   /* /proc/kmalloc_sites, live blocks by caller (ranix.kmtrack) */
extern int64_t heap_slab_pages;   /* pages the small-object classes hold: what of it is live is in heap_live_bytes */
extern int64_t heap_live_blocks, heap_live_bytes;   /* kmalloc'd and not freed (/proc/vmstat) */   /* kfree of a block that is not a live one ("kfree bad ptr") */

#endif
