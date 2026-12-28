/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What kernel/mm/vmap.c needs beside tests/host_mm: a window of 1024 pages with a
 * plain array for its page table (tests/host_vmap.c). */
#ifndef HOST_VMAP_STUB_H
#define HOST_VMAP_STUB_H
#include <stub.h>
#define ARCH_VMAP_BASE     0xFFFF900000000000UL
#define ARCH_VMAP_SIZE     (1024 * PAGE_SIZE)
#define ARCH_VMAP_TOP_SPAN (512 * PAGE_SIZE)
#define VM_READ    1
#define VM_WRITE   2
#define VM_NOFREE  0x100
typedef struct { spinlock_t fault_lock; uint64_t *root; } vm_space_t;
extern vm_space_t *kernel_vm_space;
int       vm_map_one(vm_space_t *vs, uint64_t va, uint64_t pa, uint32_t flags);
uint64_t *arch_pte_find(vm_space_t *vs, uint64_t va);
int       arch_pte_own(vm_space_t *vs, uint64_t va, uint64_t **w);
uint64_t *arch_pte_make(vm_space_t *vs, uint64_t va);
uint64_t  arch_vm_get_paddr(uint64_t *root, uint64_t va);
void      arch_pte_drop(vm_space_t *vs, uint64_t va, uint64_t *pte);
void      arch_tlb_flush_local(vm_space_t *vs, uint64_t lo, uint64_t hi);
void      arch_tlb_flush_range(vm_space_t *vs, uint64_t lo, uint64_t hi);
void     *pmm_alloc(void);
int       pmm_free(void *page);
uint64_t  pmm_free_pages(void);
void      kfree(void *p);
#endif
