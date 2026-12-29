/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/export.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/mmu.h>
#include <kernel/mm/heap.h>
#include <kernel/sync.h>
#include <kernel/hal.h>
#include <kernel/irq.h>
#include <kernel/smp.h>
#include <kernel/lib/string.h>
#include <kernel/kprintf.h>
#include <asm/mmu.h>

/* Free list is a doubly-linked list of page INDICES, with the next/prev links
 * stored in mem_map[] metadata — NOT in the free pages' own content. This makes
 * the allocator immune to a use-after-free *write* corrupting the free list
 * (which would otherwise hand the same page to two owners and cascade). The
 * indices are 32 bits wide: 16 TB of memory, and buddy_init takes no more. */
#define BUDDY_NIL 0xFFFFFFFFu

static uint32_t    free_list[BUDDY_MAX_ORDER]; /* page index of head, BUDDY_NIL = empty */
static uint64_t    _base;
uint64_t           mem_map_pages;
#define _npages mem_map_pages
static uint64_t    _managed;

static spinlock_t buddy_lock = SPINLOCK_INIT;
static uint64_t  _free_pages;

page_t *mem_map = NULL;

/* A free block's first page says so, and its order, in its flags. Only a page the
 * buddy holds is written here (under buddy_lock); a neighbour looked at for a
 * merge may be someone's, changing its own bits meanwhile, but never PG_FREE. */
_Static_assert(BUDDY_MAX_ORDER - 1 <= PG_ORDER >> PG_ORDER_SHIFT, "a block's order must fit PG_ORDER");
static void blk_set_free(uint64_t p, int ord)
{
	mem_map[p].flags = (mem_map[p].flags & ~(uint32_t)PG_ORDER) | PG_FREE | ((uint32_t)ord << PG_ORDER_SHIFT);
}
static void blk_clr_free(uint64_t p) { mem_map[p].flags &= ~(uint32_t)(PG_FREE | PG_ORDER); }
static int  blk_is_free(uint64_t p)  { return (__atomic_load_n(&mem_map[p].flags, __ATOMIC_RELAXED) & PG_FREE) != 0; }
static int  blk_free_at(uint64_t p, int ord)
{
	uint32_t fl = __atomic_load_n(&mem_map[p].flags, __ATOMIC_RELAXED);
	return (fl & (PG_FREE | PG_ORDER)) == (PG_FREE | ((uint32_t)ord << PG_ORDER_SHIFT));
}

static uint64_t pidx(uint64_t addr) { return (addr - _base) >> PAGE_SHIFT; }
static uint64_t paddr(uint64_t p)   { return _base + (p << PAGE_SHIFT); }

/* Poison-on-free: stamp the first word of every freed page and verify it on the
 * next allocation. A free page has no legitimate writer, so a changed word means
 * a use-after-free *write* hit it while it sat on the free list. Per-page (not
 * per-block) so it survives buddy split/merge. Cheap: one word touched per page. */
#define BUDDY_POISON 0x6b6b6b6b6b6b6b6bULL

static void buddy_poison(uint64_t addr, int ord)
{
	uint64_t npg = 1ul << ord;
	for (uint64_t i = 0; i < npg; i++)
		*(volatile uint64_t *)PHYS_TO_VIRT(addr + (i << PAGE_SHIFT)) = BUDDY_POISON;
}

/* A page given to the allocator at boot carries no stamp until it is first freed
 * (PG_UNSTAMPED): nobody has had it, so nobody can write to it late, and one
 * store in each page would make a guest touch all of its memory before it runs
 * anything: every VM cost its host its full size (1023 MB of 1024 at rest, where
 * Linux had 124). The caller owns the block, so its flags are its own to change. */
static int buddy_poison_ok(uint64_t addr, int ord)
{
	uint64_t npg = 1ul << ord, p = pidx(addr);
	int ok = 1;
	for (uint64_t i = 0; i < npg; i++) {
		if (p + i < _npages && (mem_map[p + i].flags & PG_UNSTAMPED))
			mem_map[p + i].flags &= ~PG_UNSTAMPED;
		else if (*(volatile uint64_t *)PHYS_TO_VIRT(addr + (i << PAGE_SHIFT)) != BUDDY_POISON)
			ok = 0;
	}
	return ok;
}

page_t *paddr_to_page(uint64_t p)
{
	uint64_t idx = p >> PAGE_SHIFT;
	return (idx >= _npages) ? NULL : &mem_map[idx];
}
EXPORT(paddr_to_page);

uint64_t page_to_paddr(page_t *page)
{
	if (!page) return 0;
	return (uint64_t)(page - mem_map) << PAGE_SHIFT;
}

/* free-list ops — operate on page indices, links live in mem_map[] */
static void push(int ord, uint64_t p)
{
	mem_map[p].free_prev = BUDDY_NIL;
	mem_map[p].free_next = free_list[ord];
	if (free_list[ord] != BUDDY_NIL)
		mem_map[free_list[ord]].free_prev = (uint32_t)p;
	free_list[ord] = (uint32_t)p;
}

static uint64_t pop(int ord)
{
	uint64_t p = free_list[ord];
	free_list[ord] = mem_map[p].free_next;
	if (free_list[ord] != BUDDY_NIL)
		mem_map[free_list[ord]].free_prev = BUDDY_NIL;
	return p;
}

static void list_remove(int ord, uint64_t p)
{
	uint32_t nx = mem_map[p].free_next, pv = mem_map[p].free_prev;
	if (pv != BUDDY_NIL) mem_map[pv].free_next = nx;
	else                 free_list[ord] = nx;
	if (nx != BUDDY_NIL) mem_map[nx].free_prev = pv;
}

/* Merge a block back into the buddy free list. Caller holds buddy_lock and has
 * already poisoned the block and run the double-free guard. */
static void buddy_free_locked(uint64_t addr, int ord)
{
	uint64_t p = pidx(addr);
	uint64_t npg = 1ul << ord;
	_free_pages += npg;
	for (uint64_t i = 0; i < npg; i++) {
		uint64_t idx = (addr + (i << PAGE_SHIFT)) >> PAGE_SHIFT;
		if (idx < _npages) mem_map[idx].refcount = 0;
	}

	while (ord < BUDDY_MAX_ORDER - 1) {
		uint64_t buddy = p ^ (1ul << ord);
		if (buddy >= _npages || !blk_free_at(buddy, ord))
			break;
		blk_clr_free(buddy);
		list_remove(ord, buddy);
		p = (p < buddy) ? p : buddy;
		ord++;
	}

	blk_set_free(p, ord);
	push(ord, p);
}

/* The poison stamps of a block just taken, checked after buddy_lock is
 * dropped: the block is the caller's alone by then, and the check reads one
 * word in each of its pages. Under the lock those reads made the hold grow
 * with the block (1024 pages for an order-10 heap grow), and in a guest whose
 * free pages the host has paged out each read can wait on the host's disk:
 * 12-20 loaded TCG boots held buddy_lock (and heap_lock) for seconds there. */
static void buddy_check_taken(void *r, int ord)
{
	if (r && !buddy_poison_ok((uint64_t)r, ord))
		kprintf(KERN_ERR "mm: use-after-free write at 0x%llx ord=%d, poison clobbered\n",
		        (unsigned long long)(uint64_t)r, ord);
}

/* Hand out the block at page p, already off the free lists, as allocated.
 * Caller holds buddy_lock, and checks the poison (buddy_check_taken) after
 * dropping it; a block parked in a magazine is checked when it is popped. */
static void *buddy_take_locked(uint64_t p, int ord)
{
	uint64_t addr = paddr(p);
	uint64_t npg = 1ul << ord;
	_free_pages -= npg;
	for (uint64_t i = 0; i < npg; i++) {
		uint64_t idx = (addr + (i << PAGE_SHIFT)) >> PAGE_SHIFT;
		if (idx < _npages) {
			mem_map[idx].refcount = 1;
			mem_map[idx].flags &= PG_MANAGED | PG_UNSTAMPED;   /* the check takes the mark */
		}
	}
	return (void *)addr;
}

/* Carve a block of `ord` off the free list (splitting larger if needed) and
 * return it allocated. Caller holds buddy_lock. NULL on OOM. */
static void *buddy_carve_locked(int ord, int quiet)
{
	int o = ord;
	while (o < BUDDY_MAX_ORDER && free_list[o] == BUDDY_NIL)
		o++;
	if (o >= BUDDY_MAX_ORDER) {
		if (!quiet) kprintf(KERN_WARN "mm: buddy out of memory, order %d\n", ord);
		return NULL;
	}

	uint64_t p = pop(o);
	uint64_t addr = paddr(p);
	blk_clr_free(p);

	while (o-- > ord) {
		uint64_t half   = addr + ((uint64_t)PAGE_SIZE << o);
		uint64_t half_p = pidx(half);
		blk_set_free(half_p, o);
		push(o, half_p);
	}

	return buddy_take_locked(p, ord);
}

static void *buddy_alloc_locked(int ord) { return buddy_carve_locked(ord, 1); }

/*
 * Per-CPU order-0 magazine. The buddy_lock is the single global serialization
 * point for every page (de)allocation; under SMP the order-0 path (page
 * tables, COW pages, slab refills) dominates and would thrash that lock. Each
 * CPU keeps a small LIFO of order-0 pages so the common alloc/free hits no
 * global lock, draining/refilling in batches when it over/underflows.
 *
 * A magazined page is, to the rest of the buddy, an ordinary allocated block:
 * bm clear (invisible to merge), off every free list. Two invariants kept by
 * hand preserve the allocator's safety machinery on the fast path:
 *   - poison: parking poisons the page, taking it verifies the stamp — the same
 *     use-after-free-write detection a buddy round-trip gives.
 *   - double-free: PG_CACHED marks a parked page (global, so a cross-CPU double
 *     free is caught too); set on park, cleared on take. PG_FREE marks one that
 *     has gone on to the free lists.
 * Fast-path access runs with IRQs off so a nested IRQ alloc can't corrupt the
 * CPU's LIFO; no global lock is taken.
 */
#define MAG_DEPTH    62          /* fits the struct in one page per CPU */
#define MAG_REFILL   16          /* batch size for drain/refill under the lock */

typedef struct {
	uint32_t n;
	uint32_t pad;
	uint64_t pg[MAG_DEPTH];      /* page indices */
} buddy_mag_t;

static buddy_mag_t *buddy_mags;  /* [ncpus]; NULL until buddy_init_percpu */
static int          buddy_nmags;

void buddy_init_percpu(int ncpus)
{
	if (ncpus < 1) ncpus = 1;
	buddy_mag_t *m = kmalloc((size_t)ncpus * sizeof(buddy_mag_t));
	if (!m) return;                 /* stay on the locked path if we can't size it */
	memset(m, 0, (size_t)ncpus * sizeof(buddy_mag_t));
	buddy_nmags = ncpus;
	smp_wmb();
	buddy_mags = m;                 /* publish last: readers gate on non-NULL */
}

static buddy_mag_t *this_mag(void)
{
	if (!buddy_mags) return NULL;
	uint64_t id = arch_get_cpu_ctx()->cpu_id;
	if (id >= (uint64_t)buddy_nmags) return NULL;
	return &buddy_mags[id];
}

void buddy_free(uint64_t addr, int ord)
{
	if (ord == 0 && buddy_mags) {
		uint64_t fl = irq_save();
		buddy_mag_t *mag = this_mag();
		if (mag) {
			uint64_t p = pidx(addr);
			uint32_t was = p < _npages ? mem_map[p].flags & (PG_CACHED | PG_FREE) : 0;
			if (was) {
				irq_restore(fl);
				kprintf(KERN_ERR "mm: double free at 0x%llx ord=0, %s\n", addr, was & PG_CACHED ? "cached" : "already free");
				return;
			}
			if (mag->n == MAG_DEPTH) {
				/* overflow: drain a batch back to the buddy under the lock */
				uint64_t f = spin_lock_irq(&buddy_lock);
				for (int i = 0; i < MAG_REFILL; i++) {
					uint64_t dp = mag->pg[--mag->n];
					mem_map[dp].flags &= ~PG_CACHED;
					buddy_free_locked(paddr(dp), 0);
				}
				spin_unlock_irq(&buddy_lock, f);
			}
			if (p < _npages) { mem_map[p].flags |= PG_CACHED; mem_map[p].refcount = 0; }
			buddy_poison(addr, 0);
			mag->pg[mag->n++] = p;
			irq_restore(fl);
			return;
		}
		irq_restore(fl);
	}

	/* stamped before the lock, as the check runs after it: a page write per
	 * page of the block does not belong in the hold. A double free stamps a
	 * block that is already stamped, the same words. */
	buddy_poison(addr, ord);
	uint64_t f = spin_lock_irq(&buddy_lock);
	uint64_t p = pidx(addr);
	/* Double-free guard: a block already on a free list, at this order or
	 * another, would be pushed twice → the same page handed to two allocators.
	 * Catch + refuse. */
	if (p < _npages && blk_is_free(p)) {
		spin_unlock_irq(&buddy_lock, f);
		kprintf(KERN_ERR "mm: double free at 0x%llx ord=%d, already free\n", addr, ord);
		return;
	}
	buddy_free_locked(addr, ord);
	spin_unlock_irq(&buddy_lock, f);
}
EXPORT(buddy_free);

volatile uint64_t buddy_direct_reclaims;   /* /proc/vmstat direct_reclaim */
volatile int mm_reclaim_ready;             /* set once the per-CPU areas exist (kernel/main.c) */

/* Give back want pages of clean file cache; the pages freed. Not from inside the
 * heap (no_reclaim) and not from a reclaim; the cache's own locks are only tried. */
uint64_t mm_reclaim_cache(uint64_t want)
{
	if (!mm_reclaim_ready) return 0;
	cpu_context_t *c = arch_get_cpu_ctx();
	if (!c || c->magic != 0xCAFEBABE || c->no_reclaim) return 0;
	c->no_reclaim++;
	uint64_t got = mm_direct_reclaim(want);
	c->no_reclaim--;
	return got;
}

/* No block: give back clean file cache and try once more. */
static void *buddy_alloc_reclaim(int ord)
{
	uint64_t want = 1ULL << ord;
	if (want < 256) want = 256;                    /* 1 MB at a time, not a page per failure */
	/* a block of order > 0 needs its buddies free too: freed cache pages land
	 * scattered, so a few rounds may be needed before two halves meet */
	for (int round = 0; round < 8; round++) {
		if (!mm_reclaim_cache(want)) return NULL;
		atomic_fetch_add64(&buddy_direct_reclaims, 1);
		uint64_t f = spin_lock_irq(&buddy_lock);
		void *r = buddy_alloc_locked(ord);
		spin_unlock_irq(&buddy_lock, f);
		buddy_check_taken(r, ord);
		if (r) return r;
	}
	return NULL;
}

void *buddy_alloc(int ord)
{
	if (ord == 0 && buddy_mags) {
		uint64_t fl = irq_save();
		buddy_mag_t *mag = this_mag();
		if (mag) {
			if (mag->n == 0) {
				/* underflow: refill a batch from the buddy under the lock.
				 * buddy_alloc_locked leaves the block poisoned (it checks no
				 * stamp), so a parked page stays poisoned for the pop check. */
				uint64_t f = spin_lock_irq(&buddy_lock);
				for (int i = 0; i < MAG_REFILL; i++) {
					void *q = buddy_alloc_locked(0);
					if (!q) break;
					uint64_t qp = pidx((uint64_t)q);
					mem_map[qp].flags |= PG_CACHED;
					mag->pg[mag->n++] = qp;
				}
				spin_unlock_irq(&buddy_lock, f);
			}
			if (mag->n) {
				uint64_t p = mag->pg[--mag->n];
				uint64_t addr = paddr(p);
				if (p < _npages) {
					mem_map[p].flags &= PG_MANAGED | PG_UNSTAMPED;   /* clears PG_CACHED */
					mem_map[p].refcount = 1;
				}
				int bad = !buddy_poison_ok(addr, 0);
				irq_restore(fl);
				if (bad)
					kprintf(KERN_ERR "mm: use-after-free write at 0x%llx ord=0, poison clobbered\n", addr);
				return (void *)addr;
			}
		}
		irq_restore(fl);
	}

	uint64_t f = spin_lock_irq(&buddy_lock);
	void *r = buddy_alloc_locked(ord);
	if (!r && buddy_mags) {
		/* Pages may be stranded in this CPU's magazine — flush it back and retry
		 * once before declaring OOM. */
		buddy_mag_t *mag = this_mag();
		if (mag) {
			while (mag->n) {
				uint64_t dp = mag->pg[--mag->n];
				mem_map[dp].flags &= ~PG_CACHED;
				buddy_free_locked(paddr(dp), 0);
			}
			r = buddy_alloc_locked(ord);
		}
	}
	spin_unlock_irq(&buddy_lock, f);
	buddy_check_taken(r, ord);
	if (!r) r = buddy_alloc_reclaim(ord);
	if (!r) kprintf(KERN_WARN "mm: buddy out of memory, order %d\n", ord);   /* after the reclaim */
	return r;
}
EXPORT(buddy_alloc);

void buddy_add_region(uint64_t addr, uint64_t size)
{
	uint64_t end = (addr + size) & ~(uint64_t)(PAGE_SIZE - 1);
	addr = (addr + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
	if (end > paddr(_npages)) end = paddr(_npages);   /* past what mem_map describes */

	for (uint64_t a = addr; a < end; a += PAGE_SIZE) {
		uint64_t idx = pidx(a);
		if (idx < _npages) { mem_map[idx].flags |= PG_MANAGED | PG_UNSTAMPED; _managed++; }
	}

	while (addr < end) {
		int o = BUDDY_MAX_ORDER - 1;
		while (o > 0) {
			uint64_t blk = (uint64_t)PAGE_SIZE << o;
			if ((addr & (blk - 1)) == 0 && addr + blk <= end)
				break;
			o--;
		}
		/* not buddy_free: that stamps the pages, and these have no stamp to keep */
		uint64_t f = spin_lock_irq(&buddy_lock);
		buddy_free_locked(addr, o);
		spin_unlock_irq(&buddy_lock, f);
		addr += (uint64_t)PAGE_SIZE << o;
	}
}

/* the pages the map covers: every page number below the end of memory */
static uint64_t map_pages(uint64_t limit)
{
	uint64_t n = limit >> PAGE_SHIFT;
	return n < BUDDY_NIL ? n : BUDDY_NIL - 1;
}

uint64_t buddy_map_size(uint64_t limit)
{
	return (map_pages(limit) * sizeof(page_t) + PAGE_SIZE - 1) & PAGE_MASK;
}

void buddy_init(uint64_t base, uint64_t limit)
{
	uint64_t total_pages = map_pages(limit);
	if (total_pages < limit >> PAGE_SHIFT)
		kprintf(KERN_WARN "mm: %llu GB of memory, only the first 16 TB are used\n",
		        (unsigned long long)(limit >> 30));

	mem_map = (page_t *)PHYS_TO_VIRT(base);

	_base       = 0;
	_npages     = total_pages;
	_free_pages = 0;

	for (int i = 0; i < BUDDY_MAX_ORDER; i++) free_list[i] = BUDDY_NIL;
	memset(mem_map, 0, buddy_map_size(limit));
}

uint64_t buddy_free_pages(void)
{
	uint64_t f = spin_lock_irq(&buddy_lock);
	uint64_t n = _free_pages;
	spin_unlock_irq(&buddy_lock, f);
	return n;
}
EXPORT(buddy_free_pages);

/* what the allocator was given: _npages also spans holes and reserved windows */
uint64_t buddy_total_pages(void) { return _managed; }
EXPORT(buddy_total_pages);

/* An order-0 page of colour (its page number's low bits, mask = colours - 1):
 * this CPU's magazine first, then a short walk of the free single pages, then a
 * block that holds every colour, split, the rest going back. NULL when none of
 * that colour is to be had; the caller decides what else will do. */
void *buddy_alloc_colour(uint32_t colour, uint32_t mask)
{
	if (buddy_mags) {
		uint64_t fl = irq_save();
		buddy_mag_t *mag = this_mag();
		for (uint32_t i = mag ? mag->n : 0; i-- > 0;) {
			uint64_t p = mag->pg[i];
			if ((p & mask) != colour) continue;
			mag->pg[i] = mag->pg[--mag->n];
			uint64_t addr = paddr(p);
			if (p < _npages) {
				mem_map[p].flags &= PG_MANAGED | PG_UNSTAMPED;   /* clears PG_CACHED */
				mem_map[p].refcount = 1;
			}
			int bad = !buddy_poison_ok(addr, 0);
			irq_restore(fl);
			if (bad)
				kprintf(KERN_ERR "mm: use-after-free write at 0x%llx ord=0, poison clobbered\n", addr);
			return (void *)addr;
		}
		irq_restore(fl);
	}
	uint64_t f = spin_lock_irq(&buddy_lock);
	void *r = NULL;
	uint64_t p = free_list[0];
	for (int n = 0; p != BUDDY_NIL && n < 64; p = mem_map[p].free_next, n++) {
		if ((p & mask) != colour) continue;
		list_remove(0, p);
		blk_clr_free(p);
		r = buddy_take_locked(p, 0);
		break;
	}
	int ord = 0;
	while ((1u << ord) <= mask) ord++;
	int o = ord;
	while (!r && o < BUDDY_MAX_ORDER && free_list[o] == BUDDY_NIL) o++;
	if (!r && o < BUDDY_MAX_ORDER) {
		uint64_t b = pidx((uint64_t)buddy_alloc_locked(ord));
		/* the block's pages are still poisoned (taking checks no stamp) */
		for (uint64_t i = 0; i < (1ull << ord); i++) {
			if (!r && ((b + i) & mask) == colour) { r = (void *)paddr(b + i); continue; }
			buddy_free_locked(paddr(b + i), 0);
		}
		if (r) {   /* the kept page: an order-0 block of its own */
			uint64_t kp = pidx((uint64_t)r);
			mem_map[kp].refcount = 1;
			mem_map[kp].flags &= PG_MANAGED | PG_UNSTAMPED;
		}
	}
	spin_unlock_irq(&buddy_lock, f);
	buddy_check_taken(r, 0);   /* the pages that went back are checked when taken */
	return r;
}
