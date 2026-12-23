/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Kernel stacks in their own window, each with an unmapped page below it.
 *
 * A kernel stack used to be four contiguous pages of the direct map. Running
 * off its base wrote silently into whatever page lay below, and only the
 * canary at the base, looked at on a context switch, might notice later (a
 * Ranix guest on Casper, 11-26: "kstack overflow detected" in
 * test_umountbusy, with no way to say who ran it off). Here each stack is a
 * slot of the window: one unmapped guard page, then the stack's pages, mapped
 * one by one from any free page (no order-2 block needed). The first push past
 * the base faults on the guard; the fault cannot push its frame on the same
 * stack, so the CPU raises a double fault, which runs on its own IST stack
 * (gdt.c) and names the overflow and the task (exceptions.c,
 * x86_kstack_guard_hit).
 *
 * The window is PDPT[508] under PML4[511], the 1 GB at 0xFFFFFFFF00000000:
 * PML4[511] is the kernel's shared slot, copied into every address space, so a
 * mapping made here is seen by all of them. Kernel text is PDPT[510], the
 * ioremap window PDPT[511].
 *
 * Freeing: up to KS_CACHE stacks stay mapped for the next task (no TLB work at
 * all, as a fork followed by an exit is the common case). Past that the pages
 * go back and the slot is unmapped on this CPU only and marked dirty: another
 * CPU may still hold its old translation. A dirty slot is reused only after
 * one shootdown has flushed every CPU, done for all slots dirty by then when
 * the clean ones run out. Nothing touches a dead task's stack in between.
 *
 * Linux has the same idea as CONFIG_VMAP_STACK (vmalloc'd stacks, a cache of
 * two per CPU). Original code. */

#include <kernel/sync.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/vm.h>
#include <kernel/mm/pmm.h>
#include <kernel/lib/string.h>
#include <kernel/kprintf.h>
#include <kernel/hal.h>
#include <asm/mmu.h>
#include <asm/cpu.h>

#define KS_WIN_BASE  0xFFFFFFFF00000000UL
#define KS_WIN_SIZE  (1UL << 30)
#define KS_PDPT_IDX  508
#define KS_MAX_SLOTS 65536
#define KS_CACHE     64
#define KS_PRESENT   (1UL << 0)
#define KS_WRITE     (1UL << 1)
#define KS_NX        ((uint64_t)x86_nx_hi << 32)
#define KS_PA_MASK   0x000FFFFFFFFFF000UL

static spinlock_t ks_lock = SPINLOCK_INIT;
static uint64_t  *ks_pd;                     /* the window's page directory */
static uint64_t   ks_slot_bytes;             /* guard + stack, set by the first allocation */
static uint32_t   ks_nslots, ks_bump;        /* slots past ks_bump were never used */
static uint8_t   *ks_cache[KS_CACHE];        /* freed stacks still mapped */
static int        ks_ncache;
static uint64_t   ks_clean[KS_MAX_SLOTS / 64], ks_dirty[KS_MAX_SLOTS / 64];
static uint64_t   ks_flush[KS_MAX_SLOTS / 64];   /* dirty when the running shootdown began */
static int        ks_ndirty, ks_flushing;
static int        ks_off;                    /* the window could not be set up: direct map */

/* The window's PDPT entry, with a page directory of its own. Called once,
 * under ks_lock, before the first slot. */
static int ks_window_init(void)
{
	uint64_t *root = (uint64_t *)PHYS_TO_VIRT((uint64_t)kernel_vm_space->root);
	uint64_t *l4 = arch_vm_la57() ? (uint64_t *)PHYS_TO_VIRT(root[511] & KS_PA_MASK) : root;
	if (!(l4[511] & KS_PRESENT)) return -1;
	uint64_t *pdpt = (uint64_t *)PHYS_TO_VIRT(l4[511] & KS_PA_MASK);
	if (pdpt[KS_PDPT_IDX] & KS_PRESENT) return -1;   /* someone else's: leave it */
	void *pd = buddy_alloc(0);
	if (!pd) return -1;
	memset((void *)PHYS_TO_VIRT((uint64_t)pd), 0, PAGE_SIZE);
	ks_pd = (uint64_t *)PHYS_TO_VIRT((uint64_t)pd);
	pdpt[KS_PDPT_IDX] = (uint64_t)pd | KS_PRESENT | KS_WRITE;
	return 0;
}

/* The PTE for va, making its page table when make is set. Under ks_lock. */
static uint64_t *ks_pte(uint64_t va, int make)
{
	uint64_t *pde = &ks_pd[(va >> 21) & 0x1FF];
	if (!(*pde & KS_PRESENT)) {
		if (!make) return NULL;
		void *pt = buddy_alloc(0);
		if (!pt) return NULL;
		memset((void *)PHYS_TO_VIRT((uint64_t)pt), 0, PAGE_SIZE);
		*pde = (uint64_t)pt | KS_PRESENT | KS_WRITE;
	}
	uint64_t *pt = (uint64_t *)PHYS_TO_VIRT(*pde & KS_PA_MASK);
	return &pt[(va >> 12) & 0x1FF];
}

static int bit_take(uint64_t *map, uint32_t n)
{
	for (uint32_t w = 0; w < (n + 63) / 64; w++)
		if (map[w]) {
			int b = __builtin_ctzll(map[w]);
			map[w] &= map[w] - 1;
			return (int)(w * 64 + b);
		}
	return -1;
}

/* A slot no CPU can hold a stale translation for, or -1. Under ks_lock. */
static int ks_slot_get(void)
{
	int s = bit_take(ks_clean, ks_nslots);
	if (s >= 0) return s;
	if (ks_bump < ks_nslots) return (int)ks_bump++;
	return -1;
}

/* Unmap a stack's pages (this CPU only) and give them back; the slot is dirty
 * until the next shootdown. Under ks_lock. */
static void ks_unmap(uint8_t *ks, int pages)
{
	for (int i = 0; i < pages; i++) {
		uint64_t va = (uint64_t)ks + (uint64_t)i * PAGE_SIZE;
		uint64_t *pte = ks_pte(va, 0);
		if (!pte || !(*pte & KS_PRESENT)) continue;
		uint64_t pa = *pte & KS_PA_MASK;
		*pte = 0;
		__asm__ volatile("invlpg (%0)" :: "r"(va) : "memory");
		buddy_free(pa, 0);
	}
	uint32_t s = (uint32_t)(((uint64_t)ks - PAGE_SIZE - KS_WIN_BASE) / ks_slot_bytes);
	ks_dirty[s / 64] |= 1ULL << (s % 64);
	ks_ndirty++;
}

/* Every clean slot is used: one shootdown makes the dirty ones clean. A stack
 * freed while it runs waits for the next one: a CPU flushed already may have
 * used it since. Under ks_lock, which is let go meanwhile, as a shootdown wants
 * IRQs on and no lock held. */
static void ks_clean_dirty(uint64_t *f)
{
	if (ks_flushing) {                  /* another CPU is at it */
		spin_unlock_irq(&ks_lock, *f);
		cpu_relax();
		*f = spin_lock_irq(&ks_lock);
		return;
	}
	ks_flushing = 1;
	memcpy(ks_flush, ks_dirty, sizeof ks_flush);
	memset(ks_dirty, 0, sizeof ks_dirty);
	ks_ndirty = 0;
	spin_unlock_irq(&ks_lock, *f);
	arch_tlb_shootdown(0, 0, 0);
	*f = spin_lock_irq(&ks_lock);
	for (uint32_t w = 0; w < KS_MAX_SLOTS / 64; w++) ks_clean[w] |= ks_flush[w];
	ks_flushing = 0;
}

uint8_t *arch_kstack_alloc(int order)
{
	int pages = 1 << order;
	uint64_t f = spin_lock_irq(&ks_lock);
	if (ks_off) {
		spin_unlock_irq(&ks_lock, f);
		void *p = buddy_alloc(order);
		return p ? (uint8_t *)PHYS_TO_VIRT((uint64_t)p) : NULL;
	}
	if (!ks_pd) {
		ks_slot_bytes = (uint64_t)(pages + 1) * PAGE_SIZE;
		ks_nslots = (uint32_t)(KS_WIN_SIZE / ks_slot_bytes);
		if (ks_nslots > KS_MAX_SLOTS) ks_nslots = KS_MAX_SLOTS;
		if (ks_window_init() < 0) {
			ks_off = 1;
			spin_unlock_irq(&ks_lock, f);
			kprintf(KERN_WARN "kstack: no window for guarded stacks, using the direct map\n");
			return arch_kstack_alloc(order);
		}
	}
	if (ks_ncache) {
		uint8_t *ks = ks_cache[--ks_ncache];
		spin_unlock_irq(&ks_lock, f);
		return ks;
	}
	int s;
	while ((s = ks_slot_get()) < 0 && (ks_ndirty || ks_flushing)) ks_clean_dirty(&f);
	if (s < 0) {
		spin_unlock_irq(&ks_lock, f);
		return NULL;
	}
	uint8_t *ks = (uint8_t *)(KS_WIN_BASE + (uint64_t)s * ks_slot_bytes + PAGE_SIZE);
	for (int i = 0; i < pages; i++) {
		void *pg = buddy_alloc(0);
		uint64_t *pte = pg ? ks_pte((uint64_t)ks + (uint64_t)i * PAGE_SIZE, 1) : NULL;
		if (!pte) {
			if (pg) buddy_free((uint64_t)pg, 0);
			ks_unmap(ks, i);   /* the pages so far; the slot goes dirty, which is safe */
			spin_unlock_irq(&ks_lock, f);
			return NULL;
		}
		*pte = (uint64_t)pg | KS_PRESENT | KS_WRITE | KS_NX;
	}
	spin_unlock_irq(&ks_lock, f);
	return ks;
}

void arch_kstack_free(uint8_t *ks, int order)
{
	uint64_t f = spin_lock_irq(&ks_lock);
	if (ks_off || (uint64_t)ks < KS_WIN_BASE || (uint64_t)ks >= KS_WIN_BASE + KS_WIN_SIZE) {
		spin_unlock_irq(&ks_lock, f);
		buddy_free(VIRT_TO_PHYS(ks), order);
		return;
	}
	if (ks_ncache < KS_CACHE) ks_cache[ks_ncache++] = ks;
	else ks_unmap(ks, 1 << order);
	spin_unlock_irq(&ks_lock, f);
}

/* An address in the stack window that reading would fault on: a guard page, or
 * a slot whose pages went back (a task gone; ks_unmap clears the entries, the
 * page tables stay, so the lookup reads no freed memory). A frame-pointer walk
 * asks first: kfree's free-trace, walking up from task_exit entered through
 * signal delivery, followed a link into a freed task's slot and faulted
 * holding heap_lock (a kernel panic under fork and SIGKILL in the test boots). */
int arch_kaddr_unreadable(uint64_t addr)
{
	if (x86_kstack_guard_hit(addr)) return 1;
	if (!ks_slot_bytes || addr < KS_WIN_BASE || addr >= KS_WIN_BASE + KS_WIN_SIZE) return 0;
	uint64_t *pte = ks_pte(addr & ~(uint64_t)(PAGE_SIZE - 1), 0);
	return !pte || !(*pte & KS_PRESENT);
}

/* Is va a stack's guard page? For the double fault: a push there means that
 * stack ran off its base. */
int x86_kstack_guard_hit(uint64_t va)
{
	if (!ks_slot_bytes || va < KS_WIN_BASE || va >= KS_WIN_BASE + KS_WIN_SIZE) return 0;
	return (va - KS_WIN_BASE) % ks_slot_bytes < PAGE_SIZE;
}
