/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_MM_VMAP_H
#define KERNEL_MM_VMAP_H

#include <uapi/types.h>

/*
 * Kernel mappings that are given back: pages from anywhere in one run of
 * addresses, and device registers for as long as somebody uses them. ioremap's
 * window is for drivers that stay; kmalloc and vmalloc need memory in one piece.
 * All of these sleep: task context, no spinlock held. kernel/mm/vmap.c.
 */

/* before the first process: later page tables take the window's top entry over */
void  vmap_init(void);
/* n pages, flags as vm_map's (VM_READ | VM_WRITE and a cache type). NULL: none left */
void *vmap_pages(const uint64_t *pa, size_t n, uint32_t flags);
/* size bytes from pa on, which need not begin a page */
void *vmap_phys(uint64_t pa, size_t size, uint32_t flags);
/* any address inside the first page of what vmap_pages or vmap_phys gave */
void  vunmap(void *va);

/* zeroed memory of any size, page by page; vmap_free gives it back */
void *vmap_alloc(size_t size);
void  vmap_free(void *va);
/* the same, near the kernel's code (CONFIG_MODULE_LOAD, kernel/module.c): written
 * first, then given the rights it is to have, on every CPU. vmap_free, too. */
void *vmap_alloc_code(size_t size);
int   vmap_protect(void *va, size_t size, uint32_t flags);
int   vmap_is(const void *va);           /* an address of this window */
uint64_t vmap_mapped_bytes(void);

#endif
