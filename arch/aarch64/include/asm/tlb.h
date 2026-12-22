/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_TLB_H
#define ASM_TLB_H

#include <kernel/mm/vm.h>

/* vm_space_t.tlb_cpu: who may hold translations of the space (tlb.c) */
#define TLB_NOBODY  (-1)
#define TLB_SEVERAL (-2)      /* else the one CPU that may */

void tlb_new_space(vm_space_t *vs);
int  tlb_cpus_init(int ncpus);

/* After a valid page or block entry for va changed. tlb_drop: no CPU uses the old
 * one any more. tlb_drop_here: this CPU does not; arch_tlb_flush_range is the
 * caller's to call for the others, once for all of a batch. */
void tlb_drop(vm_space_t *vs, uint64_t va);
void tlb_drop_here(vm_space_t *vs, uint64_t va);
/* the same for all of vs, tables included */
void tlb_drop_space(vm_space_t *vs);

/* An entry that was not valid is one now: a TLB never keeps an invalid one, so
 * there is nothing to drop, and the next access here must find it. */
static inline void tlb_entry_added(void)
{
	__asm__ volatile("dsb ishst\n isb" ::: "memory");
}

#endif
