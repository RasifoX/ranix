/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Swap core: slots, the swap cache, swap-in, and swap entries in page tables.
 *
 * A page goes out in two steps. Reclaim turns each page-table entry that maps
 * it into a swap entry (swap_out_pte): the page enters the swap cache with a
 * slot, and the entry holds a reference on the slot. Its old one on the page goes
 * when no CPU can use the old translation any more (swap_out_done). Once only the
 * cache holds the page, it is written to its slot and freed. Coming back
 * (swap_fault) the page is taken from the cache when it is still there - a fork
 * relative shares the slot - else read into a new page that enters the cache, so
 * a slot is read once however many page tables point at it. When no page table
 * points at a slot any more, the slot and its cache entry go.
 *
 * A page that was one space's alone moves its charge from memory.current to
 * memory.swap.current when its entry goes out and back when it comes in
 * (cgroup_swap_out/in); the charge goes when the last reference to the page, in
 * RAM or on swap, goes. Locks: vs->fault_lock, then swap_lock (page references are atomic). No I/O
 * is done under a spinlock. */
#include "swap_area.h"
#include <kernel/hal.h>
#include <kernel/psi.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/oom.h>
#include <kernel/mm/mmu.h>
#include <kernel/proc.h>
#include <kernel/errno.h>
#include <kernel/lib/string.h>
#include <kernel/cgroup.h>
#include <kernel/irq.h>
#include <asm/mmu.h>

swap_area_t  swap_areas[SWAP_AREAS];
spinlock_t   swap_lock = SPINLOCK_INIT;
wait_queue_t swap_wait = WAIT_QUEUE_INIT;
uint64_t     swap_nr_in, swap_nr_out;
uint64_t     swap_nr_cached;

/* The area of a swap entry, NULL if no area is on there or the slot is out of it. */
static swap_area_t *area_of(uint64_t e)
{
	unsigned i = swp_area(e);
	if (i >= SWAP_AREAS) return NULL;
	swap_area_t *a = &swap_areas[i];
	uint64_t slot = swp_slot(e);
	if (!a->count || slot == 0 || slot >= a->pages) return NULL;
	return a;
}

static uint64_t slot_lba(swap_area_t *a, uint64_t slot)
{
	return a->lba ? a->lba[slot] : slot * (PAGE_SIZE / BLOCK_SIZE);
}

int swap_io(swap_area_t *a, uint64_t slot, void *buf, int write)
{
	uint64_t lba = slot_lba(a, slot);
	int r = write ? block_write(a->bdev, lba, buf, PAGE_SIZE / BLOCK_SIZE)
	              : block_read(a->bdev, lba, buf, PAGE_SIZE / BLOCK_SIZE);
	return r ? -EIO : 0;
}

/* Under swap_lock: one reference on the slot goes; at none the slot is free. */
static void slot_put(swap_area_t *a, uint64_t slot)
{
	if (a->count[slot] == 0) return;
	if (--a->count[slot] == 0) {
		a->inuse--;
		if (zram_owns(a->bdev)) zram_discard(a->bdev, slot_lba(a, slot));
	}
}

/* Under swap_lock: a free slot with the cache's reference, as a swap entry. */
static int slot_alloc(uint64_t *e)
{
	swap_area_t *best = NULL;
	for (int i = 0; i < SWAP_AREAS; i++) {
		swap_area_t *a = &swap_areas[i];
		if (!a->on || a->draining || a->inuse + 1 >= a->pages) continue;
		if (!best || a->prio > best->prio) best = a;
	}
	if (!best) return -1;
	uint64_t s = best->next;
	for (uint64_t n = 1; n < best->pages; n++, s++) {
		if (s == 0 || s >= best->pages) s = 1;
		if (best->count[s] == 0) {
			best->count[s] = 1;
			best->inuse++;
			best->next = s + 1;
			*e = swp_make((unsigned)(best - swap_areas), s);
			return 0;
		}
	}
	return -1;
}

/* Under swap_lock: the page leaves the cache; the caller drops the cache's
 * page reference (pmm_free) itself. */
static void cache_drop(swap_area_t *a, uint64_t slot, page_t *pg)
{
	a->cache[slot] = 0;
	swap_nr_cached--;
	pg->flags &= ~(uint32_t)PG_SWAPCACHE;
	pg->swap = 0;
	slot_put(a, slot);
}

/* Under swap_lock: if nothing but the cache points at the slot, the cache
 * entry is useless; drop it. 1 when that freed the page. */
static int cache_trim(swap_area_t *a, uint64_t slot)
{
	uint64_t pa = a->cache[slot];
	if (!pa || a->count[slot] != 1) return 0;
	page_t *pg = paddr_to_page(pa);
	if (pg->flags & (PG_SWAPREAD | PG_SWAPWRITE)) return 0;   /* the I/O's end trims it */
	cache_drop(a, slot, pg);
	return pmm_free((void *)pa);
}

void swap_pte_dup(uint64_t e)
{
	uint64_t f = spin_lock_irq(&swap_lock);
	swap_area_t *a = area_of(e);
	if (a && a->count[swp_slot(e)]) a->count[swp_slot(e)]++;
	spin_unlock_irq(&swap_lock, f);
}

int swap_pte_free(uint64_t e)
{
	int gone = 0;
	uint64_t f = spin_lock_irq(&swap_lock);
	swap_area_t *a = area_of(e);
	uint64_t slot = swp_slot(e);
	if (a && a->count[slot]) {
		slot_put(a, slot);
		uint64_t pa = a->cache[slot];
		if (a->count[slot] == 0) gone = 1;
		else if (pa && a->count[slot] == 1)      /* only the cache is left */
			gone = paddr_to_page(pa)->refcount == 1;
		cache_trim(a, slot);
	}
	spin_unlock_irq(&swap_lock, f);
	return gone;
}

/* Cache pages only the cache holds now, while other page tables still point at
 * their slot: written and freed by the next reclaim (swap_writeback_pending). */
#define PENDING 64
static uint64_t pending[PENDING];
static unsigned npending;

static int page_put(uint64_t pa, int later)
{
	page_t *pg = paddr_to_page(pa);
	if (!pg || !(pg->flags & PG_SWAPCACHE)) return pmm_free((void *)pa);
	int gone = 0;
	uint64_t f = spin_lock_irq(&swap_lock);
	if (pmm_free((void *)pa)) {
		gone = 1;                        /* left the cache meanwhile */
	} else if (pg->flags & PG_SWAPCACHE) {
		swap_area_t *a = area_of(pg->swap);
		uint64_t slot = swp_slot(pg->swap);
		if (a && pg->refcount == 1 && a->count[slot] == 1) {
			gone = 1;                    /* nothing points at it: the cache goes too */
			cache_trim(a, slot);
		} else if (later && a && pg->refcount == 1 && npending < PENDING) {
			pending[npending++] = pa;    /* out already elsewhere: write it, free the RAM */
		}
	}
	spin_unlock_irq(&swap_lock, f);
	return gone;
}

int anon_page_put(uint64_t pa) { return page_put(pa, 1); }

/* A user page leaves vs's page tables: the charge goes when it was the last
 * reference, the resident size goes either way for an anonymous page (another
 * space keeps it after a fork). A page of the page cache was never charged. */
void user_pages_unmapped(vm_space_t *vs, const uint64_t *pa, int n)
{
	long gone = 0, kept = 0;
	for (int i = 0; i < n; i++) {
		page_t *pg = paddr_to_page(pa[i]);
		int anon = pg && (pg->flags & PG_ANON);
		if (anon_page_put(pa[i])) gone += PAGE_SIZE;
		else if (anon) kept += PAGE_SIZE;
	}
	if (gone) cgroup_uncharge_mem(vs, gone);
	if (kept) cgroup_unmap_mem(vs, kept);
}

void user_page_unmapped(vm_space_t *vs, uint64_t pa) { user_pages_unmapped(vs, &pa, 1); }

/* The same for a swap slot an entry in vs's tables pointed at. */
void swap_entry_unmapped(vm_space_t *vs, uint64_t e)
{
	if (swap_pte_free(e)) {
		if (!cgroup_uncharge_swap(vs, PAGE_SIZE)) cgroup_uncharge_mem(vs, PAGE_SIZE);
		else cgroup_unmap_mem(vs, PAGE_SIZE);   /* the resident size still counted the entry */
	} else {
		cgroup_unmap_mem(vs, PAGE_SIZE);
	}
}

long swap_writeback_pending(void)
{
	uint64_t take[PENDING];
	uint64_t f = spin_lock_irq(&swap_lock);
	unsigned n = npending;
	for (unsigned i = 0; i < n; i++) take[i] = pending[i];
	npending = 0;
	spin_unlock_irq(&swap_lock, f);
	return swap_writeback(take, (int)n);   /* writeback_one checks each page again */
}

void anon_page_mark(uint64_t pa)
{
	page_t *pg = paddr_to_page(pa);
	if (pg && (pg->flags & PG_MANAGED)) atomic_or32(&pg->flags, PG_ANON);
}

int swap_out_pte(vm_space_t *vs, uint64_t va, uint64_t *pte)
{
	uint64_t pa = arch_pte_page(*pte);
	page_t *pg = pa ? paddr_to_page(pa) : NULL;
	if (!pg || !(pg->flags & PG_ANON) || (pg->flags & (PG_SWAPREAD | PG_SWAPLEAVE))) return 0;
	if (pmm_must_stay(pa)) return 0;                  /* a device has it */
	if (!cgroup_swap_room(vs, PAGE_SIZE)) return 0;   /* memory.swap.max: it stays in */
	uint64_t f = spin_lock_irq(&swap_lock);
	if (pg->flags & PG_SWAPLEAVE) { spin_unlock_irq(&swap_lock, f); return 0; }   /* on its way out of another space */
	if (!(pg->flags & PG_SWAPCACHE)) {
		uint64_t e;
		if (slot_alloc(&e) != 0) { spin_unlock_irq(&swap_lock, f); return -1; }
		area_of(e)->cache[swp_slot(e)] = pa;
		swap_nr_cached++;
		pg->swap = e;
		pg->flags |= PG_SWAPCACHE;
		pmm_hold((void *)pa);                 /* the cache's reference */
	}
	uint64_t e = pg->swap;
	swap_area_t *a = area_of(e);
	if (!a || a->draining) { spin_unlock_irq(&swap_lock, f); return 0; }   /* swapoff is emptying it */
	a->count[swp_slot(e)]++;
	pg->flags |= PG_SWAPLEAVE;
	arch_pte_set(vs, va, pte, e);
	/* no other mapping (two references: the cache's and the caller's), and no
	 * entry but this one beside the cache's own count */
	int alone = pg->refcount == 2 && a->count[swp_slot(e)] == 2;
	spin_unlock_irq(&swap_lock, f);
	if (alone) cgroup_swap_out(vs, PAGE_SIZE);
	return 1;
}

/* Write one cache page whose only holder is the cache, then free it. Someone
 * may map it again while it is written: then it stays. 1 when freed. */
static int writeback_one(uint64_t pa)
{
	page_t *pg = paddr_to_page(pa);
	uint64_t f = spin_lock_irq(&swap_lock);
	if (!(pg->flags & PG_SWAPCACHE) || pg->refcount != 1 ||
	    (pg->flags & (PG_SWAPREAD | PG_SWAPWRITE))) {
		spin_unlock_irq(&swap_lock, f);
		return 0;
	}
	swap_area_t *a = area_of(pg->swap);
	uint64_t slot = swp_slot(pg->swap);
	if (!a || cache_trim(a, slot)) { spin_unlock_irq(&swap_lock, f); return a != NULL; }
	pg->flags |= PG_SWAPWRITE;
	spin_unlock_irq(&swap_lock, f);

	int err = swap_io(a, slot, (void *)PHYS_TO_VIRT(pa), 1);

	int freed = 0;
	f = spin_lock_irq(&swap_lock);
	pg->flags &= ~(uint32_t)PG_SWAPWRITE;
	if (!err) swap_nr_out++;
	if (!err && pg->refcount == 1) {
		cache_drop(a, slot, pg);
		freed = pmm_free((void *)pa);
	} else {
		cache_trim(a, slot);
	}
	spin_unlock_irq(&swap_lock, f);
	return freed;
}

long swap_writeback(const uint64_t *pages, int n)
{
	long freed = 0;
	for (int i = 0; i < n; i++) freed += writeback_one(pages[i]);
	return freed;
}

/* The pages swap_out_pte took out of vs, when no CPU translates to them any more.
 * Only now does the reference of each old mapping go, and a page nothing else
 * holds is written. Until then a CPU could still store to the page, so nobody may
 * write it out: not another reclaimer either, that has it in its own batch from
 * before it came back in and was taken again. Nor may anyone have it back: a fault
 * on another CPU mapped it, copied it for its write, and what the first CPU still
 * stored by its old translation was not in the copy (PG_SWAPLEAVE). */
long swap_out_done(vm_space_t *vs, const uint64_t *pages, int n)
{
	long freed = 0, gone = 0;
	if (n > 0) {
		uint64_t f = spin_lock_irq(&swap_lock);
		for (int i = 0; i < n; i++) paddr_to_page(pages[i])->flags &= ~(uint32_t)PG_SWAPLEAVE;
		wake_up(&swap_wait);
		spin_unlock_irq(&swap_lock, f);
	}
	for (int i = 0; i < n; i++) {
		if (page_put(pages[i], 0)) gone++;       /* unmapped meanwhile, which took it off the resident size */
		else freed += writeback_one(pages[i]);
	}
	if (gone) cgroup_uncharge_unmapped(vs, gone * PAGE_SIZE);
	return freed + gone;
}

/* A page for swap-in at va's colour (every sharer maps it at va, as forked):
 * reclaim, then the OOM killer, as a fault would. */
static uint64_t swapin_alloc(uint64_t va)
{
	for (int i = 0; i < 8; i++) {
		void *pg = pmm_alloc_colour(PMM_KEY_VA(va));
		if (pg) return (uint64_t)pg;
		if (swap_reclaim(32, RECLAIM_ANON) > 0) continue;
		if (oom_kill_alloc_ex(1) != OOM_KILLED_OTHER) break;
	}
	return 0;
}

/* Under swap_lock: put a new page in the cache for slot, being read. */
static void cache_add_reading(swap_area_t *a, uint64_t slot, uint64_t e, uint64_t pa)
{
	page_t *pg = paddr_to_page(pa);
	pmm_hold((void *)pa);                     /* the cache's; the caller keeps the first */
	pg->flags |= PG_ANON | PG_SWAPCACHE | PG_SWAPREAD;
	pg->swap = e;
	a->cache[slot] = pa;
	swap_nr_cached++;
	a->count[slot]++;
}

/* The page of swap entry e, with a reference for the caller: from the cache,
 * or read in. -ENOENT: the entry no longer names a used slot (the caller
 * looks at its page table again). -ENOMEM, -EIO. */
static int swap_in_page(uint64_t e, uint64_t *pap, uint64_t va)
{
	uint64_t slot = swp_slot(e), np = 0;
	for (;;) {
		uint64_t f = spin_lock_irq(&swap_lock);
		swap_area_t *a = area_of(e);
		if (!a || a->count[slot] == 0) { spin_unlock_irq(&swap_lock, f); break; }
		uint64_t pa = a->cache[slot];
		if (pa && (paddr_to_page(pa)->flags & (PG_SWAPREAD | PG_SWAPLEAVE))) {
			sleep_on_locked(&swap_wait, &swap_lock, f);
			continue;
		}
		if (pa) {
			pmm_hold((void *)pa);
			spin_unlock_irq(&swap_lock, f);
			if (np) buddy_free(np, 0);
			*pap = pa;
			return 0;
		}
		if (!np) {                            /* allocate unlocked, then look again */
			spin_unlock_irq(&swap_lock, f);
			if (!(np = swapin_alloc(va))) return -ENOMEM;
			continue;
		}
		cache_add_reading(a, slot, e, np);
		spin_unlock_irq(&swap_lock, f);

		int err = swap_io(a, slot, (void *)PHYS_TO_VIRT(np), 0);

		f = spin_lock_irq(&swap_lock);
		paddr_to_page(np)->flags &= ~(uint32_t)PG_SWAPREAD;
		if (err) {
			cache_drop(a, slot, paddr_to_page(np));
			pmm_free((void *)np);
		} else {
			swap_nr_in++;
		}
		wake_up(&swap_wait);
		spin_unlock_irq(&swap_lock, f);
		if (err) { pmm_free((void *)np); return err; }
		*pap = np;
		return 0;
	}
	if (np) buddy_free(np, 0);
	return -ENOENT;
}

/* The VMA flags that govern va; no VMA (heap, stack) reads as private RW. */
static uint32_t vma_flags_at(vm_space_t *vs, uint64_t va)
{
	for (vma_t *v = vs->vmas; v; v = v->next)
		if (va >= v->vaddr && va < v->vaddr + v->size) return v->flags;
	return VMA_ANON | VMA_READ | VMA_WRITE;
}

static void sync_icache(uint64_t pa, uint64_t va)
{
	arch_sync_icache_page(pa, va);
}

/* Under vs->fault_lock: map pa where swap entry e is. Our reference on pa
 * becomes the mapping's. 1 done, 0 the entry changed meanwhile. In a PROT_NONE
 * region the page comes in closed: nobody asks for it but swapoff, a debugger
 * and the drain (fault_swapped refuses the program itself). Negative: the entry's
 * table is shared since a fork, and there was no room for a copy (arch_pte_own). */
static int swap_install(vm_space_t *vs, uint64_t va, uint64_t e, uint64_t pa)
{
	uint64_t *pte;
	int r = arch_pte_own(vs, va, &pte);
	if (r) return r;
	if (!pte || *pte != e) return 0;
	uint32_t vf = vma_flags_at(vs, va);
	arch_pte_set(vs, va, pte, 0);
	uint64_t f = spin_lock_irq(&swap_lock);
	swap_area_t *a = area_of(e);
	if (a) {
		slot_put(a, swp_slot(e));             /* the entry's reference moves to the page */
		cache_trim(a, swp_slot(e));
	}
	spin_unlock_irq(&swap_lock, f);
	uint32_t mf = VM_USER | ((vf & (VMA_READ | VMA_WRITE | VMA_EXEC)) ? VM_READ : 0);   /* write and exec imply read */
	if (vf & VMA_EXEC) { mf |= VM_EXEC; sync_icache(pa, va); }
	/* a page others still hold is read-only: a write takes the COW path */
	if ((vf & VMA_WRITE) && paddr_to_page(pa)->refcount == 1) mf |= VM_WRITE;
	vm_map(vs, va, pa, mf);
	cgroup_swap_in(vs, PAGE_SIZE);            /* if it went out charged as swap */
	return 1;
}

int swap_fault(vm_space_t *vs, uint64_t va, uint64_t e, int force)
{
	if (!force && cgroup_swap_in_over(vs, PAGE_SIZE)) return FAULT_MEMCG;
	uint64_t pa = 0;
	unsigned psi = psi_enter(PSI_MEM);         /* a swap-in is a memory stall */
	int r = swap_in_page(e, &pa, va);
	psi_leave(psi);
	uint64_t lf = spin_lock_irq(&vs->fault_lock);
	const uint64_t *pte = arch_pte_find(vs, va);
	int moved = !pte || *pte != e;
	int done = (r == 0) ? swap_install(vs, va, e, pa) : 0;
	spin_unlock_irq(&vs->fault_lock, lf);
	vm_tables_settle(vs);
	if (r == 0 && done <= 0 && anon_page_put(pa)) cgroup_uncharge_unmapped(vs, PAGE_SIZE);   /* unmapped meanwhile, which took it off the resident size */
	if (done == -ENOMEM) return FAULT_NOMEM;
	if (r == 0 || moved) return 0;            /* mapped, or someone else resolved it */
	return -1;                                /* no memory, an I/O error, or a bad entry */
}

/* A signal's frame goes on the user's stack on the way back to user mode, with
 * interrupts off: a fault there may not sleep, so with the page out on swap, or no
 * memory free for a copy of it, the write fails. Then every page of it is brought in
 * as a store would, with interrupts on, as the return to user mode allows, and the
 * write runs again: more than once where other CPUs take the page away meanwhile. */
int user_frame_write(uint64_t to, const void *from, size_t n)
{
	process_t *p = task_current();
	while (copy_to_user((void *)to, from, n) != 0) {
		if (!p || !p->vm || !access_ok((void *)to, n) || spin_held_count() > 0 || fatal_signal_pending(p)) return -1;
		int r = 0;
		uint64_t f = irq_save();
		irq_enable();
		for (uint64_t va = to & PAGE_MASK; !r && va < to + n; va += PAGE_SIZE) r = vm_handle_fault_irq(va, 1, 1);
		irq_restore(f);
		if (r) return -1;
	}
	return 0;
}

#define USER_END ARCH_USER_VA_END   /* the end of user space (asm/mmu.h) */

void swap_in_all(vm_space_t *vs)
{
	uint64_t va = 0;
	while (va < USER_END) {
		uint64_t e = 0, at = 0;
		const uint64_t *pte;
		int budget = 4096;
		uint64_t lf = spin_lock_irq(&vs->fault_lock);
		while (budget-- > 0 && (pte = arch_pte_next(vs, &va, USER_END))) {
			if (swp_pte_is(*pte)) { e = *pte; at = va; break; }
			va += PAGE_SIZE;
		}
		spin_unlock_irq(&vs->fault_lock, lf);
		if (e && swap_fault(vs, at, e, 1) != 0) va = at + PAGE_SIZE;   /* cannot: go on */
	}
}

/* Swap drain (kswapd, Ranix): read pages that are out back in while memory is
 * plentiful, a few at a time, so swap empties without a swapoff or a reboot.
 * The hand goes round the spaces as reclaim's clock does; a page that cannot
 * come in (an I/O error, a cgroup at memory.max) is passed over. */
static uint64_t drain_total;

static long drain_space(vm_space_t *vs, long max)
{
	long got = 0;
	while (got < max && vs->swap_drain < USER_END) {
		uint64_t e = 0, at = 0;
		const uint64_t *pte;
		int budget = 4096;
		uint64_t lf = spin_lock_irq(&vs->fault_lock);
		while (budget-- > 0 && (pte = arch_pte_next(vs, &vs->swap_drain, USER_END))) {
			if (swp_pte_is(*pte)) { e = *pte; at = vs->swap_drain; break; }
			vs->swap_drain += PAGE_SIZE;
		}
		spin_unlock_irq(&vs->fault_lock, lf);
		if (!e) continue;
		vs->swap_drain = at + PAGE_SIZE;
		if (swap_fault(vs, at, e, 0) == 0) got++;
	}
	return got;
}

long swap_drain_some(long max)
{
	long got = 0;
	for (int n = vm_space_count(); n > 0 && got < max; n--) {
		vm_space_t *vs = vm_space_turn(VM_HAND_DRAIN);
		if (!vs) break;
		got += drain_space(vs, max - got);
		if (vs->swap_drain >= USER_END) vs->swap_drain = 0;   /* from its start next time round */
		vm_space_put(vs);
	}
	drain_total += (uint64_t)got;
	return got;
}

uint64_t swap_drained(void) { return drain_total; }

int swap_pte_at(vm_space_t *vs, uint64_t va)
{
	uint64_t lf = spin_lock_irq(&vs->fault_lock);
	const uint64_t *pte = arch_pte_find(vs, va & PAGE_MASK);
	int out = pte && swp_pte_is(*pte);
	spin_unlock_irq(&vs->fault_lock, lf);
	return out;
}

int swap_fault_at(vm_space_t *vs, uint64_t va, int force)
{
	va &= PAGE_MASK;
	uint64_t lf = spin_lock_irq(&vs->fault_lock);
	const uint64_t *pte = arch_pte_find(vs, va);
	uint64_t e = pte ? *pte : 0;
	spin_unlock_irq(&vs->fault_lock, lf);
	if (!swp_pte_is(e)) return 0;
	return swap_fault(vs, va, e, force) == 0 ? 1 : -1;
}
