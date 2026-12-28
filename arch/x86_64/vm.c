/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/export.h>
#include <kernel/mm/vm.h>
#include <kernel/sync.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/mmu.h>
#include <kernel/mm/hugetlb.h>
#include <kernel/mm/swap.h>
#include <kernel/cgroup.h>
#include <kernel/cmdline.h>
#include <kernel/lib/string.h>
#include <kernel/kprintf.h>
#include <kernel/hal.h>
#include <kernel/bug.h>
#include <kernel/errno.h>
#include <asm/mmu.h>
#include <asm/cpu.h>
#include <kernel/sched.h>

#define PT_ENTRIES  512
#define PTE_P   (1UL << 0)
#define PTE_W   (1UL << 1)
#define PTE_U   (1UL << 2)
#define PTE_PWT (1UL << 3)
#define PTE_PCD (1UL << 4)
#define PTE_A   (1UL << 5)     /* accessed: the CPU sets it, reclaim reads and clears it */
#define PTE_D   (1UL << 6)     /* written: nothing here reads it, see vm_map */
#define PTE_PS  (1UL << 7)
#define PTE_NOFREE (1UL << 9)   /* software bit: kernel-shared page, skip free on vm_destroy */
#define PTE_ANON (1UL << 10)    /* software bit: the page was PG_ANON when it went in, it counts in the resident size */
#define PTE_NX  (1UL << 63)     /* no-execute (EFER.NXE); cleared only when VM_EXEC */
/* NX only when the CPU has it (boot.S read CPUID): without NX, bit 63 is a
 * reserved bit and every walk through such an entry faults */
#define PTE_NX_IF_ANY ((uint64_t)x86_nx_hi << 32)

/* Physical-address field of a PTE (bits 51:12). Masks off both the low flag
 * bits and the high attribute bits — notably PTE_NX at bit 63 — so a leaf
 * entry's address survives extraction. */
#define PA_MASK     0x000FFFFFFFFFF000UL
#define PA_2M_MASK  0x000FFFFFFFE00000UL
#define PA_1G_MASK  0x000FFFFFC0000000UL

/* A page of a PROT_NONE mapping stays where it is, its entry closed: not
 * present, so no access gets through; the address inverted, so none is
 * speculated either (L1TF), as in a swap entry; the other bits as they were.
 * Bits 0 and 1 clear tell it from a swap entry. pte_open is the view of an
 * entry for whoever asks which page it holds. */
static inline int      pte_closed(uint64_t e) { return e && !(e & (PTE_P | SWP_PTE_MARK)); }
static inline uint64_t pte_close(uint64_t e)  { return (e & ~(PTE_P | PTE_W)) ^ PA_MASK; }
static inline uint64_t pte_open(uint64_t e)   { return pte_closed(e) ? (e ^ PA_MASK) | PTE_P : e; }


/* 5-level paging flag, cached in the high half. The raw boot symbol (la57)
 * lives at a low VA reachable only through the identity map (pml4[0]), which user
 * address spaces don't carry — reading it during a fault in user context would
 * fault again. mmu_init() seeds this while the identity map is still live. */
static int la57;
void arch_vm_set_la57(int v) { la57 = v; }
int  arch_vm_la57(void) { return la57; }

/* PML5 slots holding the kernel's 48-bit-canonical mappings under 5-level. */
#define PML5_DMAP  504   /* direct map  (0xFFFF800000000000) */
#define PML5_KTEXT 511   /* kernel text (0xFFFFFFFF80000000) */

/* a table of vs, NULL for a space's top level (pt_pages_add, vm.h) */
static uint64_t alloc_table(vm_space_t *vs)
{
	void *p = buddy_alloc(0);
	if (!p) return 0;
	memset((void *)PHYS_TO_VIRT(p), 0, PAGE_SIZE);
	pmm_page((uint64_t)p)->swap = 0;   /* table_rss, table_used */
	pt_pages_add(vs, 1);
	return (uint64_t)p;
}

static void free_table(uint64_t phys, vm_space_t *vs)
{
	buddy_free(phys, 0);
	pt_pages_add(vs, -1);
}

/* Every change of a leaf entry goes through here: the table's page_t knows how many of
 * its entries are in use and how many count in the resident size, so that fork need not
 * look at them. fault_lock held, the table this space's own (table_own). */
static inline uint32_t entry_rss(uint64_t e) { return (e & PTE_ANON) || swp_pte_is(e); }
static inline void entry_put(vm_space_t *vs, uint64_t *pte, uint64_t e)
{
	uint64_t old = *pte;
	*pte = e;
	if (vs == kernel_vm_space) return;
	page_t *t = pmm_page(VIRT_TO_PHYS(pte));
	t->table_used += (uint32_t)(e != 0) - (uint32_t)(old != 0);
	t->table_rss += entry_rss(e) - entry_rss(old);
}

/* PTE_ANON for a page as leaf entries have it, 0 for one that is never counted */
static inline uint64_t page_anon_bit(uint64_t pa)
{
	page_t *pg = pmm_page(pa);
	return pg && (pg->flags & PG_ANON) ? PTE_ANON : 0;
}

/* The PML4 the CPU reaches for user VA. In 5-level it lives under pml5[0], so
 * the rest of every walk (PML4→PDPT→PD→PT) is identical to 4-level. */
static uint64_t user_pml4(vm_space_t *vs)
{
	if (la57) {
		uint64_t *pml5 = (uint64_t *)PHYS_TO_VIRT((uint64_t)vs->root);
		return pml5[0] & ~0xFFFUL;
	}
	return (uint64_t)vs->root;
}

static uint32_t next_vm_tag(void)
{
	static volatile uint32_t last;
	return __atomic_add_fetch(&last, 1, __ATOMIC_RELAXED);
}

vm_space_t *vm_create(void)
{
	void *vs_phys = buddy_alloc(0);
	if (!vs_phys) return NULL;
	vm_space_t *vs = (vm_space_t *)PHYS_TO_VIRT(vs_phys);
	/* every field from zero: one added later and not named below kept the
	 * page's last contents (MAP_32BIT's cursor gave an odd address) */
	memset(vs, 0, __builtin_offsetof(vm_space_t, pt_left));   /* that one is read up to pt_left_n */
	vs->root = NULL;
	vs->vmas = NULL;
	vs->vma_tree.node = NULL;
	vs->vma_gone = NULL;
	vs->rss_hiwater = 0;
	vs->mem_cg = NULL;
	vs->mem_charged = 0;
	vs->pt_charged = 0;
	vs->mmap_next = ARCH_USER_MMAP_BASE;
	vs->huge1g_next = HUGE1G_VA_BASE;
	vs->brk = 0;
	vs->swap_scan = 0;
	vs->locked_all = 0;
	vs->test_hook = 0;
	vs->map_lock = (mutex_t)MUTEX_INIT;
	vs->fault_lock = (spinlock_t)SPINLOCK_INIT;

	uint64_t pml4_phys = alloc_table(NULL);
	if (!pml4_phys) { buddy_free(VIRT_TO_PHYS(vs), 0); return NULL; }

	if (la57) {
		/* User PML4 is purely user (empty); kernel mappings come from the
		 * shared boot PML4 via pml5[504]/[511]. */
		uint64_t pml5_phys = alloc_table(NULL);
		if (!pml5_phys) { free_table(pml4_phys, NULL); buddy_free(VIRT_TO_PHYS(vs), 0); return NULL; }
		uint64_t *pml5 = (uint64_t *)PHYS_TO_VIRT(pml5_phys);
		pml5[0]          = pml4_phys      | PTE_P | PTE_W | PTE_U;
		pml5[PML5_DMAP]  = (uint64_t)pml4 | PTE_P | PTE_W;
		pml5[PML5_KTEXT] = (uint64_t)pml4 | PTE_P | PTE_W;
		vs->root = (uint64_t *)pml5_phys;
	} else {
		uint64_t *root_virt  = (uint64_t *)PHYS_TO_VIRT(pml4_phys);
		uint64_t *kpml4_virt = (uint64_t *)PHYS_TO_VIRT(pml4);
		for (int i = ARCH_USER_PT_SLOTS; i < PT_ENTRIES; i++)   /* the kernel half only */
			root_virt[i] = kpml4_virt[i];
		vs->root = (uint64_t *)pml4_phys;
	}

	vs->refcount = 1;
	vs->asid = next_vm_tag();
	vs->magic = VM_SPACE_MAGIC;
	return vs;
}

vm_space_t *vm_get(vm_space_t *vs)
{
	/* Atomic: threads share a vm; concurrent create/exit on different CPUs
	 * would otherwise race this refcount and free the page tables early. */
	if (vs) { KASSERT(vs->magic == VM_SPACE_MAGIC); atomic_fetch_add32(&vs->refcount, 1); }
	return vs;
}
EXPORT(vm_get);

/* ---- leaf tables that several spaces have (fork) ----
 * The rule: a leaf table with more than one owner is not changed. The count of its
 * owners is the refcount of the page it is in. In each owner's L2 the entry that
 * leads to it has PTE_W clear, which refuses every store below it whatever the leaf
 * entries say; an L2 entry of a user space with PTE_W clear means nothing else
 * (table_lent). Whoever wants to change an entry goes through table_own first.
 *
 * Several spaces, several fault_locks, one table: the count is all they share.
 *  - It grows only at fork, by an owner, under that owner's fault_lock.
 *  - An owner that leaves has its copy made, and all its CPUs off the table, before it
 *    takes itself off the count (release). Whoever then reads 1 (acquire) under its own
 *    fault_lock is alone with it: only an owner could make it grow again, and it is the
 *    owner. It sets PTE_W and goes on as if the table had never been lent.
 *  - Two owners may copy at once. Each entry keeps the table's own reference to its page
 *    until the last owner is gone, so what one of them reads stays valid. The one store
 *    they make to the shared table, taking PTE_W off its entries, both make alike, and
 *    no translation changes by it: the L2 entries refuse the store already.
 *  - A lent table holds one reference to each page and slot, not one per owner: "is this
 *    page mine alone" means something only after table_own.
 *
 * A CPU may keep the way to a table in its paging-structure caches after the L2 entry
 * has changed (Intel SDM 3A, 4.10.3). INVLPG drops all of those on this CPU, whatever
 * address it is given; the other CPUs of the space are asked once fault_lock is dropped
 * (arch_tables_settle), and until then pt_left keeps this space on the count, so the
 * table is neither changed nor freed under them. A thread that reads by such an old way
 * finds what was there before: each change of an entry in the copy that takes a page
 * away sends its own flush, as without any sharing.
 *
 * What a table counts in the resident size is in its page_t (entry_put), so to lend one
 * costs the same however much it maps. */
static inline int table_lent(const vm_space_t *vs, uint64_t e2)
{
	return (e2 & (PTE_P | PTE_W | PTE_PS)) == PTE_P && vs != kernel_vm_space;
}

/* Eight entries, a cache line, with nothing in them: most of a small program's tables */
static inline int line_empty(const uint64_t *t)
{
	return !(t[0] | t[1] | t[2] | t[3] | t[4] | t[5] | t[6] | t[7]);
}

static inline uint32_t table_owners(uint64_t table) { return __atomic_load_n(&pmm_page(table)->refcount, __ATOMIC_ACQUIRE); }

/* One owner less. The last one takes the pages with it: returns how many came free, and
 * in *slots how many swap slots did. */
static long leaf_table_put(uint64_t table, long *slots)
{
	*slots = 0;
	if (__atomic_sub_fetch(&pmm_page(table)->refcount, 1, __ATOMIC_ACQ_REL)) return 0;
	uint64_t *l1 = (uint64_t *)PHYS_TO_VIRT(table);
	uint32_t left = pmm_page(table)->table_used;
	long pages = 0;
	for (int l = 0; left && l < PT_ENTRIES; l++) {
		if (!(l & 7) && line_empty(l1 + l)) { l += 7; continue; }
		uint64_t e1 = l1[l];
		left -= e1 != 0;
		if (!(e1 & PTE_P)) {
			if (swp_pte_is(e1)) *slots += swap_pte_free(e1);
			if (!pte_closed(e1)) continue;
			e1 = pte_open(e1);
		}
		if ((e1 & PTE_U) && !(e1 & PTE_NOFREE)) {
			uint64_t pa = e1 & PA_MASK;
			page_t *pg = pmm_page(pa);
			pages += pg && (pg->flags & PG_SWAPCACHE) ? anon_page_put(pa) : pmm_page_free(pg, pa);
		}
	}
	buddy_free(table, 0);
	return pages;
}

/* The same for a table that vs let go of while it lives: what it held went off the
 * resident size then, or is in the copy. */
static void left_table_put(vm_space_t *vs, uint64_t table)
{
	long slots, pages = leaf_table_put(table, &slots);
	for (; slots; slots--)
		if (!cgroup_uncharge_swap(vs, PAGE_SIZE)) pages++;
	if (pages) cgroup_uncharge_unmapped(vs, pages * PAGE_SIZE);
}

static void tables_left_put(vm_space_t *vs)
{
	while (vs->pt_left_n) left_table_put(vs, (uint64_t)vs->pt_left[--vs->pt_left_n] << PAGE_SHIFT);
}

void arch_tables_settle(vm_space_t *vs)
{
	uint32_t t[32];
	int n;
	do {
		n = 0;
		uint64_t lf = spin_lock_irq(&vs->fault_lock);
		while (n < 32 && vs->pt_left_n) t[n++] = vs->pt_left[--vs->pt_left_n];
		spin_unlock_irq(&vs->fault_lock, lf);
		if (!n) return;
		if (vm_tlb_elsewhere(vs)) {
			/* this CPU too: a sibling may have run here since, or the caller elsewhere */
			process_t *p = task_current();
			if (p && p->vm == vs) arch_tlb_flush_local(vs, 0, ARCH_USER_VA_END);
			arch_vm_tables_flush(vs);
		}
		for (int i = 0; i < n; i++) left_table_put(vs, (uint64_t)t[i] << PAGE_SHIFT);
	} while (n == 32);
}

/* All of from's entries in to as well: pages others may write to no more, each with a
 * reference for the new entry. to need not be cleared. */
static void leaf_table_dup(uint64_t *from, uint64_t *to)
{
	for (int l = 0; l < PT_ENTRIES; l++) {
		if (!(l & 7) && line_empty(from + l)) {
			memset(to + l, 0, 8 * sizeof(*to));
			l += 7;
			continue;
		}
		uint64_t entry = from[l], e = pte_open(entry);
		if (swp_pte_is(entry)) {
			swap_pte_dup(entry);
		} else if ((e & (PTE_P | PTE_U | PTE_NOFREE)) == (PTE_P | PTE_U)) {
			if (entry & PTE_W) from[l] = entry &= ~PTE_W;
			pmm_page_hold(pmm_page(e & PA_MASK));
		}
		to[l] = entry;
	}
}

/* The lent table that *e2 of vs leads to, at va, becomes this space's alone. fault_lock
 * held. 0, -ENOMEM, -EAGAIN (arch_pte_own). */
static int table_own(vm_space_t *vs, uint64_t va, uint64_t *e2)
{
	uint64_t table = *e2 & PA_MASK;
	if (table_owners(table) == 1) {
		*e2 |= PTE_W;   /* a CPU that still has it read-only faults once more, and that drops it there */
		return 0;
	}
	if (vs->pt_left_n == PT_LEFT_MAX) return -EAGAIN;
	uint64_t mine = vs->pt_spare;
	vs->pt_spare = 0;
	if (!mine && !(mine = (uint64_t)buddy_alloc(0))) return -ENOMEM;
	leaf_table_dup((uint64_t *)PHYS_TO_VIRT(table), (uint64_t *)PHYS_TO_VIRT(mine));
	pmm_page(mine)->swap = pmm_page(table)->swap;   /* table_rss, table_used */
	__atomic_store_n(e2, mine | PTE_P | PTE_W | PTE_U, __ATOMIC_RELEASE);
	__asm__ volatile("invlpg (%0)" :: "r"(va) : "memory");
	/* asked after the store: a CPU that starts to use the space from here on walks the new way */
	if (vm_tlb_elsewhere(vs)) vs->pt_left[vs->pt_left_n++] = (uint32_t)(table >> PAGE_SHIFT);
	else left_table_put(vs, table);
	return 0;
}

/* The L2 entry for va, NULL where no L2 table is (nothing there, or a 1 GB page) */
static uint64_t *l2_entry(vm_space_t *vs, uint64_t va)
{
	uint64_t e4 = ((uint64_t *)PHYS_TO_VIRT(user_pml4(vs)))[(va >> 39) & 0x1FF];
	if (!(e4 & PTE_P)) return NULL;
	uint64_t e3 = ((uint64_t *)PHYS_TO_VIRT(e4 & PA_MASK))[(va >> 30) & 0x1FF];
	if (!(e3 & PTE_P) || (e3 & PTE_PS)) return NULL;
	return &((uint64_t *)PHYS_TO_VIRT(e3 & PA_MASK))[(va >> 21) & 0x1FF];
}

int arch_pte_own(vm_space_t *vs, uint64_t va, uint64_t **w)
{
	uint64_t *e2 = l2_entry(vs, va);
	if (w) *w = NULL;
	if (!e2 || !(*e2 & PTE_P) || (*e2 & PTE_PS)) return 0;
	int r = table_lent(vs, *e2) ? table_own(vs, va, e2) : 0;
	if (!r && w) *w = &((uint64_t *)PHYS_TO_VIRT(*e2 & PA_MASK))[(va >> 12) & 0x1FF];
	return r;
}

int arch_table_shared(vm_space_t *vs, uint64_t va)
{
	uint64_t *e2 = l2_entry(vs, va);
	return e2 && table_lent(vs, *e2) && table_owners(*e2 & PA_MASK) > 1;
}

long arch_table_leave(vm_space_t *vs, uint64_t va, uint64_t end)
{
	if ((va & (HUGE_PAGE_SIZE - 1)) || end - va < HUGE_PAGE_SIZE || vs->pt_left_n == PT_LEFT_MAX) return -1;
	if (!arch_table_shared(vs, va)) return -1;
	uint64_t *e2 = l2_entry(vs, va), table = *e2 & PA_MASK;
	long rss = pmm_page(table)->table_rss;
	__atomic_store_n(e2, 0, __ATOMIC_RELEASE);
	vs->pt_left[vs->pt_left_n++] = (uint32_t)(table >> PAGE_SHIFT);
	pt_pages_add(vs, -1);
	cgroup_uncharge_tables(vs, 1);
	return rss;
}

void vm_destroy(vm_space_t *vs)
{
	if (!vs) return;
	KASSERT(vs->magic == VM_SPACE_MAGIC);
	if (atomic_sub_fetch32(&vs->refcount, 1) > 0) return;

	vma_free_space(vs);   /* last thread gone — the address space's regions die with it */

	if (!vs->root) { vs->magic = 0; buddy_free(VIRT_TO_PHYS(vs), 0); return; }

	long freed = 0;

	uint64_t l4_phys = user_pml4(vs);   /* under pml5[0] in 5-level */
	uint64_t *l4 = (uint64_t *)PHYS_TO_VIRT(l4_phys);

	/* The user half: slots below ARCH_USER_PT_SLOTS are all this space's own */
	for (int i = 0; i < ARCH_USER_PT_SLOTS; i++) {
		if (!(l4[i] & PTE_P)) continue;

		uint64_t l3_phys = l4[i] & ~0xFFFUL;
		uint64_t *l3 = (uint64_t *)PHYS_TO_VIRT(l3_phys);
		for (int j = 0; j < 512; j++) {
			uint64_t e3 = pte_open(l3[j]);
			if (!(e3 & PTE_P)) continue;
			if (e3 & PTE_PS) {
				if (e3 & PTE_U) {                                    /* 1GB block */
					if (huge1g_refcount(e3 & PA_1G_MASK) == 1) freed += HUGE_1G_SIZE;
					huge1g_put(e3 & PA_1G_MASK);
				}
				continue;
			}

			uint64_t l2_phys = e3 & ~0xFFFUL;
			uint64_t *l2 = (uint64_t *)PHYS_TO_VIRT(l2_phys);
			for (int k = 0; k < 512; k++) {
				if (!(l2[k] & PTE_P)) continue;
				if (l2[k] & PTE_PS) {
					if (l2[k] & PTE_U) {
						huge2m_account(-1);
						uint64_t pa = l2[k] & PA_2M_MASK;
						for (int l = 0; l < 512; l++)
							freed += PAGE_SIZE * pmm_page_free(pmm_page(pa + (uint64_t)l * PAGE_SIZE), pa + (uint64_t)l * PAGE_SIZE);
					}
					continue;
				}

				long slots;
				freed += PAGE_SIZE * leaf_table_put(l2[k] & PA_MASK, &slots);
				freed += PAGE_SIZE * slots;
				pt_pages_add(vs, -1);
			}
			free_table(l2_phys, vs);
		}
		free_table(l3_phys, vs);
	}

	cgroup_uncharge_mem(vs, freed);
	tables_left_put(vs);   /* no CPU runs vs any more */
	if (vs->pt_spare) buddy_free(vs->pt_spare, 0);
	cgroup_vm_release(vs);

	free_table(l4_phys, NULL);                               /* user PML4 */
	if (la57) free_table((uint64_t)vs->root, NULL);  /* PML5 */
	vs->magic = 0;                                   /* poison before free: trips a later use-after-free */
	buddy_free(VIRT_TO_PHYS(vs), 0);
}
EXPORT(vm_destroy);

static uint64_t get_or_alloc(vm_space_t *vs, uint64_t table_phys, uint64_t idx, uint64_t eflags)
{
	uint64_t *table = (uint64_t *)PHYS_TO_VIRT(table_phys);
	if (table[idx] & PTE_P) {
		if (table[idx] & PTE_PS) {
			/* split 2MB huge page into 512 4KB pages */
			uint64_t base = table[idx] & PA_2M_MASK;
			uint64_t attr = table[idx] & (PTE_P | PTE_W | PTE_U | PTE_NX);
			uint64_t pt_phys  = alloc_table(vs);
			if (!pt_phys) return 0;
			cgroup_charge_table(vs);
			uint64_t *pt_virt = (uint64_t *)PHYS_TO_VIRT(pt_phys);
			for (int j = 0; j < PT_ENTRIES; j++) {
				uint64_t pa = base + (uint64_t)j * PAGE_SIZE;
				entry_put(vs, &pt_virt[j], pa | attr | (attr & PTE_U ? page_anon_bit(pa) : 0));
			}
			if (attr & PTE_U) huge2m_account(-1);   /* 512 small pages from here on */
			table[idx] = pt_phys | PTE_P | PTE_W | PTE_U;
			/* flush TLB — whole CR3 reload since we're changing a huge entry */
			__asm__ volatile("mov %%cr3, %%rax; mov %%rax, %%cr3" ::: "rax", "memory");
			return pt_phys;
		}
		/* propagate PTE_U flag to intermediate tables */
		table[idx] |= eflags & PTE_U;
		return table[idx] & ~0xFFFUL;
	}
	if (pte_closed(table[idx])) return 0;   /* a closed 1 GB page: no table takes its place */
	uint64_t child_phys = alloc_table(vs);
	if (!child_phys) return 0;
	cgroup_charge_table(vs);
	table[idx] = child_phys | eflags;
	return child_phys;
}

/* The leaf table for va under the L2 table pd_phys, made or split off a 2 MB page where
 * there is none, this space's own where fork shared it. 0: no room. */
static uint64_t leaf_table(vm_space_t *vs, uint64_t pd_phys, uint64_t va)
{
	uint64_t *e2 = &((uint64_t *)PHYS_TO_VIRT(pd_phys))[(va >> 21) & 0x1FF];
	if (table_lent(vs, *e2) && table_own(vs, va, e2)) return 0;
	return get_or_alloc(vs, pd_phys, (va >> 21) & 0x1FF, PTE_P | PTE_W | PTE_U);
}

/* The leaf entry that maps paddr with flags where old (opened) stood. */
static uint64_t leaf_entry(uint64_t paddr, uint32_t flags, uint64_t old)
{
	uint64_t entry = (paddr & ~0xFFFUL) | PTE_P;
	if (flags & VM_WRITE)   entry |= PTE_W;
	if (flags & VM_USER)    entry |= PTE_U;
	if (flags & VM_NOCACHE) entry |= PTE_PWT | PTE_PCD;
	if (flags & VM_WC)      entry |= PTE_PWT;   /* PAT 1 is WC, see arch_pat_init */
	if (flags & VM_DEVICE)  entry |= PTE_PWT | PTE_PCD;
	if (flags & VM_NOFREE)  entry |= PTE_NOFREE;   /* shared page: don't free on teardown */
	if (!(flags & VM_EXEC)) entry |= PTE_NX_IF_ANY;
	/* The page is about to be used: with A clear (and D, before a store) the
	 * first access stops while the CPU sets the bit in memory, which takes
	 * longer than mapping the page did. */
	entry |= PTE_A | ((flags & VM_WRITE) ? PTE_D : 0);
	/* a remap of the same page (mprotect, a fault going writable) keeps its owner
	 * and, for device memory, its cache type */
	if ((old & PTE_P) && (old & PA_MASK) == (paddr & PA_MASK))
		entry |= old & (PTE_NOFREE | PTE_PWT | PTE_PCD | PTE_ANON);
	else if ((entry & (PTE_U | PTE_NOFREE)) == PTE_U)
		entry |= page_anon_bit(paddr);
	return vm_no_access(flags) ? pte_close(entry) : entry;
}

int vm_map(vm_space_t *vs, uint64_t vaddr, uint64_t paddr, uint32_t flags)
{
	flags = vm_fork_waits(vs, flags);
	uint64_t eflags = PTE_P | PTE_W | PTE_U;

	uint64_t pdp_phys = get_or_alloc(vs, user_pml4(vs), (vaddr >> 39) & 0x1FF, eflags);
	if (!pdp_phys) return -1;
	uint64_t pd_phys  = get_or_alloc(vs, pdp_phys,           (vaddr >> 30) & 0x1FF, eflags);
	if (!pd_phys)  return -1;
	uint64_t pt_phys  = leaf_table(vs, pd_phys, vaddr);
	if (!pt_phys)  return -1;

	uint64_t *pt = (uint64_t *)PHYS_TO_VIRT(pt_phys);
	uint64_t old = pte_open(pt[(vaddr >> 12) & 0x1FF]), entry = leaf_entry(paddr, flags, old);
	entry_put(vs, &pt[(vaddr >> 12) & 0x1FF], entry);
	/* a page mapped over a swapped-out one replaces it: the slot goes */
	if (swp_pte_is(old)) swap_entry_unmapped(vs, old);

	/* Only a present entry can be in a TLB: one that was empty needs no flush
	 * (Intel SDM 3A, optional invalidation). invlpg also empties the caches of
	 * the upper levels, so each page of a new region paid for a full walk. */
	if (old & PTE_P) __asm__ volatile("invlpg (%0)" :: "r"(vaddr) : "memory");
	return 0;
}

/* Map a 2 MB block at the PD level. paddr must be 2 MB-aligned. */
int vm_map_huge(vm_space_t *vs, uint64_t vaddr, uint64_t paddr, uint32_t flags)
{
	uint64_t eflags = PTE_P | PTE_W | PTE_U;

	uint64_t pdp_phys = get_or_alloc(vs, user_pml4(vs), (vaddr >> 39) & 0x1FF, eflags);
	if (!pdp_phys) return -1;
	uint64_t pd_phys  = get_or_alloc(vs, pdp_phys,           (vaddr >> 30) & 0x1FF, eflags);
	if (!pd_phys)  return -1;

	uint64_t *pd = (uint64_t *)PHYS_TO_VIRT(pd_phys);
	uint64_t old = pd[(vaddr >> 21) & 0x1FF];
	if (table_lent(vs, old)) return -1;   /* not empty, and perhaps not ours to free */
	uint64_t entry = (paddr & ~0x1FFFFFUL) | PTE_P | PTE_PS;
	if (flags & VM_WRITE)   entry |= PTE_W;
	if (flags & VM_USER)    entry |= PTE_U;
	if (flags & VM_NOCACHE) entry |= PTE_PWT | PTE_PCD;
	if (flags & VM_WC)      entry |= PTE_PWT;   /* PAT 1 is WC, see arch_pat_init */
	if (!(flags & VM_EXEC)) entry |= PTE_NX_IF_ANY;
	pd[(vaddr >> 21) & 0x1FF] = entry;
	/* it took the place of an (empty) leaf table: another CPU may still walk
	 * that one, so the caller frees it after the flush (vm_table_gone) */
	if ((old & PTE_P) && !(old & PTE_PS)) vs->pt_unhooked = old & PA_MASK;
	if (flags & VM_USER) huge2m_account(1);

	__asm__ volatile("invlpg (%0)" :: "r"(vaddr) : "memory");
	return 0;
}

/* Map a 1 GB block at the PDPT level. paddr must be 1 GB-aligned. */
int vm_map_huge_1g(vm_space_t *vs, uint64_t vaddr, uint64_t paddr, uint32_t flags)
{
	uint64_t eflags = PTE_P | PTE_W | PTE_U;

	uint64_t pdp_phys = get_or_alloc(vs, user_pml4(vs), (vaddr >> 39) & 0x1FF, eflags);
	if (!pdp_phys) return -1;

	uint64_t *pdp = (uint64_t *)PHYS_TO_VIRT(pdp_phys);
	uint64_t entry = (paddr & ~0x3FFFFFFFUL) | PTE_P | PTE_PS;
	if (flags & VM_WRITE)   entry |= PTE_W;
	if (flags & VM_USER)    entry |= PTE_U;
	if (flags & VM_NOCACHE) entry |= PTE_PWT | PTE_PCD;
	if (flags & VM_WC)      entry |= PTE_PWT;   /* PAT 1 is WC, see arch_pat_init */
	if (!(flags & VM_EXEC)) entry |= PTE_NX_IF_ANY;
	if (vm_no_access(flags)) entry = pte_close(entry);
	pdp[(vaddr >> 30) & 0x1FF] = entry;

	__asm__ volatile("invlpg (%0)" :: "r"(vaddr) : "memory");
	return 0;
}

/* The first address at or past vaddr whose page table exists: an empty PML4,
 * PDPT or PD entry is skipped whole, so unmapping a large reservation costs its
 * populated part, not 4 KB steps through 32 GB of nothing. */
uint64_t vm_skip_empty(vm_space_t *vs, uint64_t vaddr)
{
	uint64_t *l4 = (uint64_t *)PHYS_TO_VIRT(user_pml4(vs));
	uint64_t e4 = l4[(vaddr >> 39) & 0x1FF];
	if (!(e4 & PTE_P)) return (vaddr | ((1UL << 39) - 1)) + 1;
	uint64_t *pdp = (uint64_t *)PHYS_TO_VIRT(e4 & ~0xFFFUL);
	uint64_t e3 = pte_open(pdp[(vaddr >> 30) & 0x1FF]);
	if (!(e3 & PTE_P)) return (vaddr | ((1UL << 30) - 1)) + 1;
	if (e3 & PTE_PS) return vaddr;
	uint64_t *pd = (uint64_t *)PHYS_TO_VIRT(e3 & ~0xFFFUL);
	uint64_t e2 = pd[(vaddr >> 21) & 0x1FF];
	if (!(e2 & PTE_P)) return (vaddr | ((1UL << 21) - 1)) + 1;
	return vaddr;
}

void vm_unmap(vm_space_t *vs, uint64_t vaddr)
{
	/* Serialize against concurrent faults in a shared address space. */
	uint64_t lf  = spin_lock_irq(&vs->fault_lock);
	uint64_t pte = 0;
	while (arch_pte_own(vs, vaddr, NULL)) {
		spin_unlock_irq(&vs->fault_lock, lf);
		vm_table_room(vs);
		lf = spin_lock_irq(&vs->fault_lock);
	}

	uint64_t huge_base = 0, huge1g = 0;
	uint64_t *l4 = (uint64_t *)PHYS_TO_VIRT(user_pml4(vs));
	if (l4[(vaddr >> 39) & 0x1FF] & PTE_P) {
		uint64_t *pdp = (uint64_t *)PHYS_TO_VIRT(l4[(vaddr >> 39) & 0x1FF] & ~0xFFFUL);
		uint64_t pdpe = pte_open(pdp[(vaddr >> 30) & 0x1FF]);
		if ((pdpe & PTE_P) && (pdpe & PTE_PS)) {
			/* 1 GB block */
			if (pdpe & PTE_U) huge1g = pdpe & PA_1G_MASK;
			pdp[(vaddr >> 30) & 0x1FF] = 0;
			__asm__ volatile("invlpg (%0)" :: "r"(vaddr) : "memory");
		} else if (pdpe & PTE_P) {
			uint64_t *pd = (uint64_t *)PHYS_TO_VIRT(pdpe & ~0xFFFUL);
			uint64_t pde = pd[(vaddr >> 21) & 0x1FF];
			if ((pde & PTE_P) && (pde & PTE_PS)) {
				if (pde & PTE_U) huge_base = pde & PA_2M_MASK;
				pd[(vaddr >> 21) & 0x1FF] = 0;
				__asm__ volatile("invlpg (%0)" :: "r"(vaddr) : "memory");
			} else if (pde & PTE_P) {
				uint64_t *pt = (uint64_t *)PHYS_TO_VIRT(pde & ~0xFFFUL);
				pte = pte_open(pt[(vaddr >> 12) & 0x1FF]);
				entry_put(vs, &pt[(vaddr >> 12) & 0x1FF], 0);
				__asm__ volatile("invlpg (%0)" :: "r"(vaddr) : "memory");
			}
		}
	}

	spin_unlock_irq(&vs->fault_lock, lf);

	/* Force the other CPUs to drop their stale entry for this page BEFORE the
	 * page is freed/reused — a sibling thread in the same address space may
	 * still have a writable TLB entry. Done outside fault_lock so a sibling
	 * spinning on it (IRQ-off) can still ack the shootdown IPI. */
	if ((pte || huge_base || huge1g) && vm_tlb_elsewhere(vs))
		arch_tlb_flush_range(vs, vaddr, vaddr + PAGE_SIZE);
	vm_tables_settle(vs);

	if (huge1g) {
		if (huge1g_refcount(huge1g) == 1) cgroup_uncharge_mem(vs, HUGE_1G_SIZE);
		huge1g_put(huge1g);
	} else if (huge_base) {
		long freed = 0;
		huge2m_account(-1);
		for (int i = 0; i < 512; i++)
			freed += PAGE_SIZE * pmm_free((void *)(huge_base + (uint64_t)i * PAGE_SIZE));
		cgroup_uncharge_mem(vs, freed);
		cgroup_unmap_mem(vs, 512L * PAGE_SIZE - freed);   /* the rest a fork child still maps */
	} else if ((pte & PTE_P) && (pte & PTE_U) && !(pte & PTE_NOFREE)) {
		user_page_unmapped(vs, pte & PA_MASK);
	} else if (swp_pte_is(pte)) {
		swap_entry_unmapped(vs, pte);
	}
}

/* ---- tables that map nothing any more ----
 * A table is freed in this order, and in no other:
 *   1. under fault_lock its 512 entries are seen to be zero and the entry that
 *      leads to it is cleared (trim_unlink). Whoever fills an entry holds
 *      fault_lock and walks from the top, so none is filled after that.
 *   2. The lock is dropped. Software walks tables only under fault_lock and
 *      keeps no pointer into one past it, so none is left in this one.
 *   3. Every CPU that has the space loaded drops its TLB and its paging-structure
 *      caches, which may lead a walk to the table although the entry is gone
 *      (Intel SDM vol. 3A, "Caching Translation Information": invalidation, and
 *      propagating changes to several processors). A load of CR3 does it; no
 *      entry here is global and CR4.PCIDE is off. All CPUs are asked, not only
 *      those tagged with the space: one on its way out of it carries the new tag
 *      a moment before the new CR3 (arch_vm_switch), and answers after both.
 *   4. The table goes to the allocator.
 * Until 3 a CPU may still set accessed bits in or read zeros from the table: it
 * is neither freed nor written before. A page fault taken from such zeros finds
 * the space's real tables and runs the access again. */
#define TRIM_BATCH 64    /* tables per flush */
#define TRIM_LOOK  512   /* tables looked at under one hold of the lock */
typedef struct { int n, looked; uint64_t table[TRIM_BATCH]; } trim_t;

static int table_empty(const uint64_t *t)
{
	for (int i = 0; i < PT_ENTRIES; i += 8)
		if (!line_empty(t + i)) return 0;
	return 1;
}

static void trim_unlink(uint64_t *entry, trim_t *b)
{
	uint64_t table = *entry & PA_MASK;
	b->looked++;
	if (!table_empty((uint64_t *)PHYS_TO_VIRT(table))) return;
	__atomic_store_n(entry, 0, __ATOMIC_RELEASE);
	b->table[b->n++] = table;
}

/* Take the empty tables of [va, hi) out, a lower one before the one above it.
 * Returns where to go on: hi, or less when the batch is full. fault_lock held. */
static uint64_t trim_step(vm_space_t *vs, uint64_t va, uint64_t hi, trim_t *b)
{
	uint64_t *l4 = (uint64_t *)PHYS_TO_VIRT(user_pml4(vs));
	while (va < hi) {
		if (b->n > TRIM_BATCH - 3 || b->looked >= TRIM_LOOK) return va;   /* as below */
		uint64_t *e4 = &l4[(va >> 39) & 0x1FF];
		if (!(*e4 & PTE_P)) { va = (va | ((1UL << 39) - 1)) + 1; continue; }
		uint64_t *e3 = &((uint64_t *)PHYS_TO_VIRT(*e4 & PA_MASK))[(va >> 30) & 0x1FF];
		uint64_t end3 = (va | ((1UL << 30) - 1)) + 1;
		if ((*e3 & PTE_P) && !(*e3 & PTE_PS)) {
			uint64_t *l2 = (uint64_t *)PHYS_TO_VIRT(*e3 & PA_MASK);
			for (; va < end3 && va < hi; va = (va | ((1UL << 21) - 1)) + 1) {
				/* room for this one and the two above it */
				if (b->n > TRIM_BATCH - 3 || b->looked >= TRIM_LOOK) return va;
				uint64_t *e2 = &l2[(va >> 21) & 0x1FF];
				if ((*e2 & PTE_P) && !(*e2 & PTE_PS)) trim_unlink(e2, b);
			}
			trim_unlink(e3, b);
		}
		va = end3;
		if (va >= hi || !(va & ((1UL << 39) - 1))) trim_unlink(e4, b);
	}
	return hi;
}

/* step 3, for the other CPUs */
void arch_vm_tables_flush(vm_space_t *vs)
{
	if (vm_tlb_elsewhere(vs)) arch_tlb_shootdown(0, 0, 0);
}

/* The empty tables of [lo, hi) go. May sleep; no spinlock held. */
void arch_vm_trim_tables(vm_space_t *vs, uint64_t lo, uint64_t hi)
{
	trim_t b;
	for (uint64_t va = lo & ~((1UL << 21) - 1); va < hi; ) {
		b.n = b.looked = 0;
		uint64_t lf = spin_lock_irq(&vs->fault_lock);
		va = trim_step(vs, va, hi, &b);
		if (b.n) {
			cgroup_uncharge_tables(vs, b.n);
			uint64_t cr3;   /* this CPU's own */
			__asm__ volatile("mov %%cr3, %0; mov %0, %%cr3" : "=r"(cr3) :: "memory");
		}
		spin_unlock_irq(&vs->fault_lock, lf);
		if (b.n) arch_vm_tables_flush(vs);   /* not under fault_lock: others spin on it and must answer */
		for (int i = 0; i < b.n; i++) free_table(b.table[i], vs);
		cond_resched();
	}
}

uint64_t arch_vm_get_paddr(uint64_t *pml4_phys, uint64_t vaddr)
{
	/* Callers pass vs->root; under 5-level that's the PML5 — descend pml5[0]. */
	if (la57)
		pml4_phys = (uint64_t *)(((uint64_t *)PHYS_TO_VIRT((uint64_t)pml4_phys))[0] & ~0xFFFUL);
	uint64_t *pml4 = (uint64_t *)PHYS_TO_VIRT(pml4_phys);
	uint64_t p4i = (vaddr >> 39) & 0x1FF;
	uint64_t p3i = (vaddr >> 30) & 0x1FF;
	uint64_t p2i = (vaddr >> 21) & 0x1FF;
	uint64_t p1i = (vaddr >> 12) & 0x1FF;

	if (!(pml4[p4i] & PTE_P)) return 0;
	uint64_t *pdp = (uint64_t *)PHYS_TO_VIRT(pml4[p4i] & ~0xFFFUL);

	uint64_t e3 = pte_open(pdp[p3i]);
	if (!(e3 & PTE_P)) return 0;
	if (e3 & PTE_PS) return (e3 & PA_1G_MASK) | (vaddr & 0x3FFFFFFFUL);

	uint64_t *pd = (uint64_t *)PHYS_TO_VIRT(e3 & ~0xFFFUL);
	if (!(pd[p2i] & PTE_P)) return 0;
	if (pd[p2i] & PTE_PS) return (pd[p2i] & PA_2M_MASK) | (vaddr & 0x1FFFFFUL);

	uint64_t *pt = (uint64_t *)PHYS_TO_VIRT(pd[p2i] & ~0xFFFUL);
	uint64_t e1 = pte_open(pt[p1i]);
	return (e1 & PTE_P) ? e1 & PA_MASK : 0;
}

int arch_vm_closed(vm_space_t *vs, uint64_t va)
{
	const uint64_t *pte = arch_pte_find(vs, va);
	if (pte) return pte_closed(*pte);
	uint64_t e4 = ((uint64_t *)PHYS_TO_VIRT(user_pml4(vs)))[(va >> 39) & 0x1FF];   /* a 1 GB page */
	return (e4 & PTE_P) && pte_closed(((uint64_t *)PHYS_TO_VIRT(e4 & ~0xFFFUL))[(va >> 30) & 0x1FF]);
}

void arch_pte_drop(vm_space_t *vs, uint64_t va, uint64_t *pte) { (void)va; entry_put(vs, pte, 0); }

/* Past this many pages one CR3 load (user pages are not global) costs less than
 * an invlpg for each: Linux's tlb_single_page_flush_ceiling. */
#define TLB_ONE_BY_ONE 33
void arch_tlb_flush_local(vm_space_t *vs, uint64_t lo, uint64_t hi)
{
	(void)vs;
	if ((hi - lo) / PAGE_SIZE <= TLB_ONE_BY_ONE) {
		for (uint64_t v = lo; v < hi; v += PAGE_SIZE) __asm__ volatile("invlpg (%0)" :: "r"(v) : "memory");
		return;
	}
	uint64_t cr3;
	__asm__ volatile("mov %%cr3, %0; mov %0, %%cr3" : "=r"(cr3) :: "memory");
}

uint64_t vm_next_huge(vm_space_t *vs, uint64_t va, uint64_t end)
{
	uint64_t *l4 = (uint64_t *)PHYS_TO_VIRT(user_pml4(vs));
	for (uint64_t v = va; v < end; ) {
		uint64_t e4 = l4[(v >> 39) & 0x1FF];
		if (!(e4 & PTE_P)) { v = (v | ((1UL << 39) - 1)) + 1; continue; }
		uint64_t e3 = pte_open(((uint64_t *)PHYS_TO_VIRT(e4 & ~0xFFFUL))[(v >> 30) & 0x1FF]);
		if (!(e3 & PTE_P)) { v = (v | ((1UL << 30) - 1)) + 1; continue; }
		if (e3 & PTE_PS) return v;
		uint64_t e2 = ((uint64_t *)PHYS_TO_VIRT(e3 & ~0xFFFUL))[(v >> 21) & 0x1FF];
		if ((e2 & PTE_P) && (e2 & PTE_PS)) return v;
		v = (v | ((1UL << 21) - 1)) + 1;
	}
	return end;
}

const uint64_t *arch_pte_next(vm_space_t *vs, uint64_t *va, uint64_t end)
{
	uint64_t *l4 = (uint64_t *)PHYS_TO_VIRT(user_pml4(vs));
	for (uint64_t v = *va & PAGE_MASK; v < end; ) {
		uint64_t e4 = l4[(v >> 39) & 0x1FF];
		if (!(e4 & PTE_P)) { v = (v | ((1UL << 39) - 1)) + 1; continue; }
		uint64_t e3 = ((uint64_t *)PHYS_TO_VIRT(e4 & ~0xFFFUL))[(v >> 30) & 0x1FF];
		if (!(e3 & PTE_P) || (e3 & PTE_PS)) { v = (v | ((1UL << 30) - 1)) + 1; continue; }
		uint64_t e2 = ((uint64_t *)PHYS_TO_VIRT(e3 & ~0xFFFUL))[(v >> 21) & 0x1FF];
		if (!(e2 & PTE_P) || (e2 & PTE_PS)) { v = (v | ((1UL << 21) - 1)) + 1; continue; }
		*va = v;
		return &((uint64_t *)PHYS_TO_VIRT(e2 & ~0xFFFUL))[(v >> 12) & 0x1FF];
	}
	*va = end;
	return NULL;
}

/* The user page-table pages of vs below its top level (/proc/PID/status VmPTE),
 * and how many of its leaf tables map nothing (fault_lock held). */
void arch_vm_table_stats(vm_space_t *vs, uint64_t *tables, uint64_t *empty_leaves)
{
	uint64_t n = 0, e = 0;   /* the top level is not counted, as Linux's VmPTE */
	uint64_t *l4 = (uint64_t *)PHYS_TO_VIRT(user_pml4(vs));
	for (int i = 0; i < ARCH_USER_PT_SLOTS; i++) {
		if (!(l4[i] & PTE_P)) continue;
		n++;
		uint64_t *l3 = (uint64_t *)PHYS_TO_VIRT(l4[i] & ~0xFFFUL);
		for (int j = 0; j < 512; j++) {
			if (!(l3[j] & PTE_P) || (l3[j] & PTE_PS)) continue;
			n++;
			uint64_t *l2 = (uint64_t *)PHYS_TO_VIRT(l3[j] & ~0xFFFUL);
			for (int k = 0; k < 512; k++) {
				if (!(l2[k] & PTE_P) || (l2[k] & PTE_PS)) continue;
				n++;
				uint64_t *l1 = (uint64_t *)PHYS_TO_VIRT(l2[k] & ~0xFFFUL);
				int used = 0;
				for (int l = 0; l < 512 && !used; l++) used = l1[l] != 0;
				if (!used) e++;
			}
		}
	}
	*tables = n;
	*empty_leaves = e;
}

const uint64_t *arch_pte_find(vm_space_t *vs, uint64_t va)
{
	uint64_t v = va & PAGE_MASK;
	const uint64_t *pte = arch_pte_next(vs, &v, (va & PAGE_MASK) + PAGE_SIZE);
	return pte && v == (va & PAGE_MASK) ? pte : NULL;
}

void arch_pte_set(vm_space_t *vs, uint64_t va, uint64_t *pte, uint64_t val)
{
	entry_put(vs, pte, val);
	__asm__ volatile("invlpg (%0)" :: "r"(va) : "memory");
}

void arch_pte_rights(vm_space_t *vs, uint64_t va, uint64_t *pte, uint64_t pa, uint32_t fl)
{
	(void)va;
	entry_put(vs, pte, leaf_entry(pa, fl, pte_open(*pte)));
}

int arch_pte_young(uint64_t *pte)
{
	return (__atomic_fetch_and(pte, ~PTE_A, __ATOMIC_RELAXED) & PTE_A) != 0;
}

uint64_t arch_pte_page(uint64_t e)
{
	e = pte_open(e);
	if ((e & PTE_P) && (e & PTE_U) && !(e & PTE_NOFREE)) return e & PA_MASK;
	return 0;
}

uint64_t *arch_pte_make(vm_space_t *vs, uint64_t va)
{
	const uint64_t eflags = PTE_P | PTE_W | PTE_U;
	uint64_t t = user_pml4(vs);
	for (int shift = 39; t && shift > 21; shift -= 9) t = get_or_alloc(vs, t, (va >> shift) & 0x1FF, eflags);
	if (t) t = leaf_table(vs, t, va);
	return t ? &((uint64_t *)PHYS_TO_VIRT(t))[(va >> 12) & 0x1FF] : NULL;
}

/* In one step: a CPU may set the accessed and dirty bits at any time. The count of the
 * table it leaves follows, entry_put does the other. */
void arch_pte_move(vm_space_t *vs, uint64_t from, uint64_t *src, uint64_t to, uint64_t *dst)
{
	(void)from; (void)to;
	uint64_t e = __atomic_exchange_n(src, 0, __ATOMIC_ACQ_REL);
	if (vs != kernel_vm_space) {
		page_t *t = pmm_page(VIRT_TO_PHYS(src));
		t->table_used -= e != 0;
		t->table_rss -= entry_rss(e);
	}
	entry_put(vs, dst, e);
}

static inline void entries_swap(uint64_t *a, uint64_t *b) { uint64_t e = *a; *a = *b; *b = e; }

/* The entry above a 2 MB or 1 GB unit goes with all that is under it. Tables that
 * are left at the new place, holding nothing, take the old one. */
long arch_move_whole(vm_space_t *vs, uint64_t from, uint64_t to, uint64_t len, int go)
{
	const uint64_t eflags = PTE_P | PTE_W | PTE_U, gb = 1UL << 30, mb2 = 1UL << 21;
	uint64_t *l4 = (uint64_t *)PHYS_TO_VIRT(user_pml4(vs));
	uint64_t e4 = l4[(from >> 39) & 0x1FF], left;
	if (!(e4 & PTE_P)) { left = (from | ((1UL << 39) - 1)) + 1 - from; return (long)(left < len ? left : len); }
	uint64_t *e3 = &((uint64_t *)PHYS_TO_VIRT(e4 & ~0xFFFUL))[(from >> 30) & 0x1FF];
	if (!*e3) { left = (from | (gb - 1)) + 1 - from; return (long)(left < len ? left : len); }
	int whole = !((from | to) & (gb - 1)) && len >= gb;
	if (!whole && (!(*e3 & PTE_P) || (*e3 & PTE_PS))) return -1;   /* a 1 GB page is never split: the caller sees to it */
	uint64_t t = get_or_alloc(vs, user_pml4(vs), (to >> 39) & 0x1FF, eflags);
	if (!t) return -1;
	if (whole) {
		if (go) entries_swap(e3, &((uint64_t *)PHYS_TO_VIRT(t))[(to >> 30) & 0x1FF]);
		return (long)gb;
	}
	uint64_t l2 = *e3 & ~0xFFFUL, *e2 = &((uint64_t *)PHYS_TO_VIRT(l2))[(from >> 21) & 0x1FF];
	if (!(*e2 & PTE_P)) { left = (from | (mb2 - 1)) + 1 - from; return (long)(left < len ? left : len); }
	if (!((from | to) & (mb2 - 1)) && len >= mb2) {
		t = get_or_alloc(vs, t, (to >> 30) & 0x1FF, eflags);
		if (!t) return -1;
		if (go) entries_swap(e2, &((uint64_t *)PHYS_TO_VIRT(t))[(to >> 21) & 0x1FF]);
		return (long)mb2;
	}
	if ((*e2 & PTE_PS) && !get_or_alloc(vs, l2, (from >> 21) & 0x1FF, eflags)) return -1;   /* split */
	return 0;
}

/* The other CPUs that run vs drop [start, end) (all of it when empty) after a
 * PTE downgrade; this one has flushed its own TLB already. While pages that moved
 * may still be reached by their old addresses, all of it goes, here as well. */
void arch_tlb_flush_range(vm_space_t *vs, uint64_t start, uint64_t end)
{
	if (!vm_tlb_elsewhere(vs)) return;
	if (__atomic_load_n(&vs->tlb_moved, __ATOMIC_ACQUIRE)) {
		uint64_t cr3;
		__asm__ volatile("mov %%cr3, %0; mov %0, %%cr3" : "=r"(cr3) :: "memory");
		start = end = 0;
	}
	arch_tlb_shootdown(vs->asid, start, end);
}

void arch_vm_switch(uint64_t root_phys, uint32_t asid)
{
	/* Skip the CR3 reload (which flushes the non-global TLB) when the
	 * address space is unchanged — avoids needless flushes on thread
	 * switches and same-task re-runs. asid tells spaces apart: a dead space's
	 * root page can come back as the next one's, and its walks must not. */
	uint64_t cur;
	__asm__ volatile("mov %%cr3, %0" : "=r"(cur));
	if ((cur & ~0xFFFUL) == (root_phys & ~0xFFFUL) && arch_get_cpu_ctx()->vm_tag == asid)
		return;
	/* the tag first: a shootdown looks at it to tell who needs the interrupt */
	arch_get_cpu_ctx()->vm_tag = asid;
	__asm__ volatile("mov %0, %%cr3" :: "r"(root_phys) : "memory");
}

/* fork, one leaf table at va: a user page turns read-only in both spaces (COW)
 * and gains a reference; a page out on swap gains a reference on its slot. A
 * pinned page (KVM guest memory a device reaches by its physical address) is
 * copied for the child instead, the parent keeping it writable: a COW share
 * would hand the parent a new page on its next write while the device stayed
 * on the old one (Linux: page_needs_cow_for_dma). Ranges marked MADV_DONTFORK
 * or MADV_WIPEONFORK give the child nothing and leave the parent as it was.
 * -1: no memory for a copy. */
static int copy_leaf_table(vm_space_t *vs, vm_space_t *nvs, uint64_t *l1_old, uint64_t *l1_new,
                           uint64_t va, int any, fork_cache_t *fc)
{
	for (int l = 0; l < 512; l++, va += PAGE_SIZE) {
		uint64_t entry = l1_old[l], e = entry;
		if (!entry) continue;
		if (any && vm_fork_policy(vs, va, fc) != FORK_SHARE) continue;
		if (!(entry & PTE_P)) {
			if (swp_pte_is(entry)) { swap_pte_dup(entry); entry_put(nvs, &l1_new[l], entry); nvs->fork_shared++; }
			if (!pte_closed(entry)) continue;
			e = pte_open(entry);   /* shared as any page, closed in both */
		}
		if ((e & PTE_U) && !(e & PTE_NOFREE)) {
			uint64_t pa = e & PA_MASK;
			if (vm_fork_must_copy(vs, pa)) {
				uint64_t n = vm_fork_copy_page(pa);
				if (!n) return -1;
				e = (e & ~PA_MASK) | n | PTE_ANON;
				entry_put(nvs, &l1_new[l], pte_closed(entry) ? pte_close(e) : e);
				nvs->fork_copied++;
				continue;
			}
			if (entry & PTE_W) l1_old[l] = entry &= ~PTE_W;
			page_t *pg = pmm_page(pa);
			pmm_page_hold(pg);
			if (pg && (pg->flags & PG_ANON)) {   /* the page cache was never charged */
				nvs->fork_shared++;
				entry |= PTE_ANON;
			}
		}
		entry_put(nvs, &l1_new[l], entry);
	}
	return 0;
}

/* Test kernels only (ranix.test_hooks): a table's two numbers against its entries. */
static void table_check(uint64_t table)
{
	static int on = -1;
	if (on < 0) on = cmdline_has("ranix.test_hooks") ? 1 : 0;
	if (!on) return;
	const uint64_t *l1 = (const uint64_t *)PHYS_TO_VIRT(table);
	uint32_t used = 0, rss = 0;
	for (int l = 0; l < PT_ENTRIES; l++) {
		uint64_t e = pte_open(l1[l]);
		used += e != 0;
		if ((e & (PTE_P | PTE_U | PTE_NOFREE)) == (PTE_P | PTE_U)) rss += page_anon_bit(e & PA_MASK) != 0;
		else rss += swp_pte_is(e);
	}
	page_t *t = pmm_page(table);
	if (used == t->table_used && rss == t->table_rss) return;
	kprintf(KERN_ERR "mm: page table %lx has %u entries, %u resident, and counts %u, %u\n",
	        (unsigned long)table, used, rss, t->table_used, t->table_rss);
	kpanic("mm: a page table's count is wrong");
}

/* fork, one leaf table: the child has it as well (see "leaf tables that several spaces
 * have"). Returns 0 for one that maps nothing: the child makes its own when it needs one.
 * The parent's CPUs may store through it until vm_copy's flush. */
static int lend_table(vm_space_t *nvs, uint64_t *e2_old, uint64_t *e2_new)
{
	uint64_t table = *e2_old & PA_MASK;
	page_t *t = pmm_page(table);
	table_check(table);
	if (!t->table_used) return 0;
	*e2_old &= ~PTE_W;
	__atomic_add_fetch(&t->refcount, 1, __ATOMIC_RELAXED);
	*e2_new = *e2_old;
	nvs->fork_shared += t->table_rss;
	return 1;
}

/* fork, one 1 GB slot at va: its 2 MB blocks COW (write-protected in both, one
 * reference per page) and its leaf tables lent, or through copy_leaf_table where the
 * child is not to have all that is in them: a range it gets nothing of (any), a page a
 * device holds. -1: no memory for a table or a copy. */
static int copy_l2_table(vm_space_t *vs, vm_space_t *nvs, uint64_t *l2_old, uint64_t *l2_new,
                         uint64_t va, int any, fork_cache_t *fc)
{
	const uint64_t eflags = PTE_P | PTE_W | PTE_U;
	long tables = 0;   /* each space counts the tables it has, shared or not, as it does its pages */
	for (int k = 0; k < 512; k++) {
		if (!(l2_old[k] & PTE_P)) continue;
		uint64_t va2 = va | ((uint64_t)k << 21);
		if (l2_old[k] & PTE_PS) {
			if (any && vm_fork_policy(vs, va2, fc) != FORK_SHARE) continue;
			uint64_t entry = l2_old[k];
			if (entry & PTE_U) {
				entry &= ~PTE_W;
				l2_old[k] = entry;
				uint64_t pa = entry & PA_2M_MASK;
				for (int l = 0; l < 512; l++)
					pmm_page_hold(pmm_page(pa + (uint64_t)l * PAGE_SIZE));
				nvs->fork_shared += 512;
			}
			l2_new[k] = entry;
			continue;
		}
		if (!any && !vs->has_pinned) {
			int lent = lend_table(nvs, &l2_old[k], &l2_new[k]);
			nvs->fork_tables += lent;
			tables += lent;
			continue;
		}
		uint64_t *l1_old = (uint64_t *)PHYS_TO_VIRT(l2_old[k] & ~0xFFFUL);
		if (table_empty(l1_old)) continue;   /* the child makes its own when it needs one */
		uint64_t l1_new_phys = alloc_table(nvs);
		if (!l1_new_phys) return -1;
		nvs->fork_tables++;
		l2_new[k] = l1_new_phys | eflags;
		if (copy_leaf_table(vs, nvs, l1_old, (uint64_t *)PHYS_TO_VIRT(l1_new_phys), va2, any, fc)) return -1;
	}
	if (tables) pt_pages_add(nvs, tables);
	return 0;
}

vm_space_t *vm_copy(vm_space_t *vs)
{
	vm_tables_keep();
	void *new_vs_phys = buddy_alloc(0);
	if (!new_vs_phys) return NULL;
	vm_space_t *new_vs = (vm_space_t *)PHYS_TO_VIRT(new_vs_phys);
	/* every field from zero, as vm_create: one added later and not named
	 * below kept the page's last contents (vm.max_map_count's count came out
	 * as noise and refused every mmap after a fork) */
	memset(new_vs, 0, __builtin_offsetof(vm_space_t, pt_left));
	new_vs->vmas = NULL;
	new_vs->vma_tree.node = NULL;
	new_vs->vma_gone = NULL;
	new_vs->rss_hiwater = 0;
	new_vs->mem_cg = NULL;
	new_vs->mem_charged = 0;
	new_vs->pt_charged = 0;
	new_vs->mmap_next = vs->mmap_next;
	new_vs->mmap32_next = vs->mmap32_next;
	new_vs->huge1g_next = vs->huge1g_next;
	new_vs->brk = vs->brk;
	new_vs->swap_scan = 0;
	new_vs->locked_all = 0; new_vs->test_hook = 0;   /* as Linux: mlockall is not inherited */
	new_vs->map_lock = (mutex_t)MUTEX_INIT;
	new_vs->refcount = 1;
	new_vs->asid = next_vm_tag();
	new_vs->fault_lock = (spinlock_t)SPINLOCK_INIT;
	new_vs->magic = VM_SPACE_MAGIC;
	new_vs->fork_copied = 0;
	new_vs->fork_shared = 0;
	new_vs->rss = 0;

	uint64_t root_phys = alloc_table(NULL);   /* the new user PML4 */
	if (!root_phys) goto oom;
	uint64_t *l4_new = (uint64_t *)PHYS_TO_VIRT(root_phys);

	if (la57) {
		uint64_t pml5_phys = alloc_table(NULL);
		if (!pml5_phys) { free_table(root_phys, NULL); goto oom; }
		uint64_t *pml5 = (uint64_t *)PHYS_TO_VIRT(pml5_phys);
		pml5[0]          = root_phys      | PTE_P | PTE_W | PTE_U;
		pml5[PML5_DMAP]  = (uint64_t)pml4 | PTE_P | PTE_W;
		pml5[PML5_KTEXT] = (uint64_t)pml4 | PTE_P | PTE_W;
		new_vs->root = (uint64_t *)pml5_phys;   /* user PML4 stays kernel-free */
	} else {
		new_vs->root = (uint64_t *)root_phys;
		uint64_t *kpml4 = (uint64_t *)PHYS_TO_VIRT(pml4);
		for (int i = ARCH_USER_PT_SLOTS; i < 512; i++)
			l4_new[i] = kpml4[i];
	}

	/* Lock the parent across the walk: sibling threads may fault concurrently,
	 * and vm_copy both reads and write-protects the parent's leaf PTEs. */
	uint64_t lf = spin_lock_irq(&vs->fault_lock);
	uint32_t made = ++vs->ro_made;
	int any = vm_fork_any(vs);   /* a DONTFORK or WIPEONFORK range to look out for */
	fork_cache_t fc = { 0, 0, FORK_SHARE };

	uint64_t *l4_old = (uint64_t *)PHYS_TO_VIRT(user_pml4(vs));

	uint64_t eflags = PTE_P | PTE_W | PTE_U;

	for (int i = 0; i < ARCH_USER_PT_SLOTS; i++) {
		if (!(l4_old[i] & PTE_P)) continue;

		uint64_t *l3_old = (uint64_t *)PHYS_TO_VIRT(l4_old[i] & ~0xFFFUL);
		uint64_t l3_new_phys = alloc_table(new_vs);
		if (!l3_new_phys) { spin_unlock_irq(&vs->fault_lock, lf); goto oom; }
		uint64_t *l3_new = (uint64_t *)PHYS_TO_VIRT(l3_new_phys);
		l4_new[i] = l3_new_phys | eflags;
		new_vs->fork_tables++;

		for (int j = 0; j < 512; j++) {
			uint64_t e3 = pte_open(l3_old[j]);
			if (!(e3 & PTE_P)) continue;
			uint64_t va3 = ((uint64_t)i << 39) | ((uint64_t)j << 30);
			if (e3 & PTE_PS) {
				/* 1 GB block: COW it — write-protect both, bump the pool
				 * refcount, copy the entry. A write fault copies the 1 GB. */
				if (any && vm_fork_policy(vs, va3, &fc) != FORK_SHARE) continue;
				uint64_t entry = l3_old[j];
				if (entry & PTE_U) {
					entry &= ~PTE_W;
					l3_old[j] = entry;
					huge1g_get(e3 & PA_1G_MASK);
				}
				l3_new[j] = entry;
				continue;
			}

			uint64_t *l2_old = (uint64_t *)PHYS_TO_VIRT(l3_old[j] & ~0xFFFUL);
			uint64_t l2_new_phys = alloc_table(new_vs);
			if (!l2_new_phys) { spin_unlock_irq(&vs->fault_lock, lf); goto oom; }
			uint64_t *l2_new = (uint64_t *)PHYS_TO_VIRT(l2_new_phys);
			l3_new[j] = l2_new_phys | eflags;
			new_vs->fork_tables++;

			if (copy_l2_table(vs, new_vs, l2_old, l2_new, va3, any, &fc)) {
				spin_unlock_irq(&vs->fault_lock, lf);
				goto oom;
			}
		}
	}

	spin_unlock_irq(&vs->fault_lock, lf);

	uint64_t cr3;
	__asm__ volatile("mov %%cr3, %0; mov %0, %%cr3" : "=r"(cr3) :: "memory");

	/* The parent's leaf PTEs were write-protected for COW. A sibling thread of
	 * the parent on another CPU still holds writable TLB entries and would write
	 * straight through, breaking copy-on-write. Shoot them down (outside
	 * fault_lock). */
	arch_tlb_flush_range(vs, 0, 0);
	vm_ro_known(vs, made);

	return new_vs;

oom:
	vm_destroy(new_vs);
	return NULL;
}
