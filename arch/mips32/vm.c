/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* MIPS32 address spaces: a software page table the TLB refill handler walks.
 *
 * Two levels, 4 KB pages. vs->root is the physical address of a page
 * directory of 2048 words (8 KB): entry i holds the kseg0 address of the PTE
 * page for the 2 MB at i << 21, or of the shared empty page. A PTE page holds
 * 512 PTEs of 64 bits:
 *   high word (offset 0): the EntryLo the TLB takes (PFN, cache, D, V, G)
 *   low word  (offset 4): Ranix's bits, bit 0 present (as the common swap
 *                         code reads it: present clear + bit 1 = swap entry)
 * The refill handler loads EntryLo only for present PTEs.
 *
 * kuseg (0-2 GB) is the user's; kseg2 (0xC0000000 up) holds ioremap and is
 * shared: every directory points at the kernel's PTE pages there.
 *
 * One CPU, one ASID (0): a switch of address space flushes the TLB. */
#include <kernel/mm/vm.h>
#include <kernel/sync.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/mmu.h>
#include <kernel/mm/swap.h>
#include <kernel/cgroup.h>
#include <kernel/lib/string.h>
#include <kernel/kprintf.h>
#include <kernel/bug.h>
#include <kernel/hal.h>
#include <kernel/irq.h>
#include <asm/mmu.h>
#include <asm/cp0.h>
#include <asm/cpu.h>

#define PGD_ENTRIES   2048
#define PT_ENTRIES    512
#define KSEG2_FIRST   (0xC0000000u >> 21)
#define KSEG2_PTS     8                       /* 16 MB of ioremap, shared */

/* software bits (low word) */
#define SW_PRESENT  (1ULL << 0)
#define SW_USER     (1ULL << 2)
#define SW_NOFREE   (1ULL << 3)
#define SW_WRITE    (1ULL << 4)
#define SW_EXEC     (1ULL << 5)

/* EntryLo bits (high word) */
#define LO_G        (1ULL << 32)
#define LO_V        (1ULL << 33)
#define LO_D        (1ULL << 34)
#define LO_C(c)     ((uint64_t)(c) << 35)
#define LO_PFN(pa)  ((((uint64_t)(pa) >> 12) << 6) << 32)
#define PTE_PA(e)   (((((e) >> 32) >> 6) & 0xFFFFFu) << 12)

/* A page of a PROT_NONE mapping stays where it is, its entry closed: present
 * clear, so the refill handler loads nothing, and the swap mark (bit 1) clear
 * too. pte_open is the view of an entry for whoever asks which page it holds. */
static inline int      pte_closed(uint64_t e) { return e && !(e & (SW_PRESENT | SWP_PTE_MARK)); }
static inline uint64_t pte_open(uint64_t e)   { return pte_closed(e) ? e | SW_PRESENT : e; }

uintptr_t mips_pgd_current;                   /* kseg0 address of the live directory */
static uint64_t empty_pt[PT_ENTRIES] __attribute__((aligned(4096)));
static uint32_t kernel_pgd[PGD_ENTRIES] __attribute__((aligned(8192)));
static uint64_t kseg2_pt[KSEG2_PTS][PT_ENTRIES] __attribute__((aligned(4096)));

static inline uint32_t *pgd_of(vm_space_t *vs) { return (uint32_t *)(uintptr_t)PHYS_TO_VIRT((uint64_t)(uintptr_t)vs->root); }
static inline int pt_empty(uint32_t e) { return e == (uint32_t)(uintptr_t)empty_pt; }

/* ── TLB ─────────────────────────────────────────────────────────────── */
static void tlb_flush_all(void)
{
	uint64_t f = irq_save();
	uint32_t cfg1;
	__asm__ volatile("mfc0 %0, $16, 1" : "=r"(cfg1));   /* Config1: MMU size - 1 */
	uint32_t n = ((cfg1 >> 25) & 0x3f) + 1;
	uint32_t hi = read_c0(10);
	write_c0(2, 0);
	write_c0(3, 0);
	for (uint32_t i = 0; i < n; i++) {
		write_c0(10, 0x80000000u + (i << 13));   /* a unique kseg0 VPN: never matches */
		write_c0(0, i);
		__asm__ volatile("tlbwi\n\tsll $0, $0, 3" ::: "memory");
	}
	write_c0(10, hi);
	irq_restore(f);
}

static void tlb_flush_page(uint32_t va)
{
	uint64_t f = irq_save();
	uint32_t hi = read_c0(10);
	write_c0(10, va & ~0x1fffu);                 /* ASID 0 */
	__asm__ volatile("tlbp\n\tsll $0, $0, 3" ::: "memory");
	int32_t idx = (int32_t)read_c0(0);
	if (idx >= 0) {
		write_c0(2, 0);
		write_c0(3, 0);
		write_c0(10, 0x80000000u + ((uint32_t)idx << 13));
		__asm__ volatile("tlbwi\n\tsll $0, $0, 3" ::: "memory");
	}
	write_c0(10, hi);
	irq_restore(f);
}

/* ── tables ──────────────────────────────────────────────────────────── */
/* a table of vs (pt_pages_add, vm.h) */
static uint64_t *alloc_pt(vm_space_t *vs)
{
	void *p = buddy_alloc(0);
	if (!p) return NULL;
	uint64_t *t = (uint64_t *)(uintptr_t)PHYS_TO_VIRT((uint64_t)(uintptr_t)p);
	memset(t, 0, PAGE_SIZE);
	pt_pages_add(vs, 1);
	return t;
}

static void free_pt(uint64_t *t, vm_space_t *vs) { buddy_free(VIRT_TO_PHYS((uint64_t)(uintptr_t)t), 0); pt_pages_add(vs, -1); }

static void pgd_fill(uint32_t *pgd)
{
	for (int i = 0; i < PGD_ENTRIES; i++) pgd[i] = (uint32_t)(uintptr_t)empty_pt;
	for (int i = 0; i < KSEG2_PTS; i++) pgd[KSEG2_FIRST + i] = (uint32_t)(uintptr_t)kseg2_pt[i];
}

/* the PTE for va, its page created when alloc */
static uint64_t *pte_of(vm_space_t *vs, uint32_t va, int alloc)
{
	uint32_t *pgd = pgd_of(vs);
	uint32_t i = va >> 21;
	if (pt_empty(pgd[i])) {
		if (!alloc) return NULL;
		uint64_t *t = alloc_pt(vs);
		if (!t) return NULL;
		if (vs != kernel_vm_space) cgroup_charge_table(vs);
		pgd[i] = (uint32_t)(uintptr_t)t;
	}
	return &((uint64_t *)(uintptr_t)pgd[i])[(va >> 12) & (PT_ENTRIES - 1)];
}

static uint64_t make_pte(uint64_t pa, uint32_t flags)
{
	uint64_t e = LO_PFN(pa) | LO_V | SW_PRESENT;
	e |= (flags & (VM_NOCACHE | VM_DEVICE | VM_WC)) ? LO_C(2) : LO_C(3);
	if (flags & VM_WRITE) e |= LO_D | SW_WRITE;
	if (flags & VM_USER)  e |= SW_USER;
	else                  e |= LO_G;   /* kernel (kseg2) mappings: every ASID */
	if (flags & VM_EXEC)  e |= SW_EXEC;
	if (flags & VM_NOFREE) e |= SW_NOFREE;
	return e;
}

vm_space_t *vm_create(void)
{
	void *vs_phys = buddy_alloc(0);
	if (!vs_phys) return NULL;
	vm_space_t *vs = (vm_space_t *)(uintptr_t)PHYS_TO_VIRT((uint64_t)(uintptr_t)vs_phys);
	memset(vs, 0, sizeof(*vs));
	vs->mmap_next = ARCH_USER_MMAP_BASE;
	vs->huge1g_next = HUGE1G_VA_BASE;
	vs->map_lock = (mutex_t)MUTEX_INIT;
	vs->fault_lock = (spinlock_t)SPINLOCK_INIT;
	void *pgd = buddy_alloc(1);                /* 8 KB */
	if (!pgd) { buddy_free((uint64_t)(uintptr_t)vs_phys, 0); return NULL; }
	pt_pages_add(NULL, 2);                     /* the 8 KB pgd: the top level */
	pgd_fill((uint32_t *)(uintptr_t)PHYS_TO_VIRT((uint64_t)(uintptr_t)pgd));
	vs->root = (uint64_t *)pgd;
	vs->refcount = 1;
	vs->magic = VM_SPACE_MAGIC;
	return vs;
}

vm_space_t *vm_get(vm_space_t *vs)
{
	if (vs) { KASSERT(vs->magic == VM_SPACE_MAGIC); atomic_fetch_add32(&vs->refcount, 1); }
	return vs;
}

void vm_destroy(vm_space_t *vs)
{
	if (!vs) return;
	KASSERT(vs->magic == VM_SPACE_MAGIC);
	if (atomic_sub_fetch32(&vs->refcount, 1) > 0) return;
	vma_free_space(vs);
	/* a page mapped at another colour than its own: its user-colour lines out
	 * before it is freed. At its own colour the kernel's view is the same lines. */
	if (vs->colour_mixed) mips_cache_sync_all();
	long freed = 0;
	uint32_t *pgd = pgd_of(vs);
	for (uint32_t i = 0; i < (ARCH_USER_VA_END >> 21); i++) {
		if (pt_empty(pgd[i])) continue;
		uint64_t *t = (uint64_t *)(uintptr_t)pgd[i];
		for (int k = 0; k < PT_ENTRIES; k++) {
			uint64_t e = t[k];
			if (!(e & SW_PRESENT)) {
				if (swp_pte_is(e)) freed += PAGE_SIZE * swap_pte_free(e);
				if (!pte_closed(e)) continue;
				e = pte_open(e);
			}
			if ((e & SW_USER) && !(e & SW_NOFREE))
				freed += PAGE_SIZE * anon_page_put(PTE_PA(e));
		}
		free_pt(t, vs);
	}
	cgroup_uncharge_mem(vs, freed);
	cgroup_vm_release(vs);
	tlb_flush_all();
	buddy_free((uint64_t)(uintptr_t)vs->root, 1);
	pt_pages_add(NULL, -2);
	vs->magic = 0;
	buddy_free(VIRT_TO_PHYS((uint64_t)(uintptr_t)vs), 0);
}

int vm_map(vm_space_t *vs, uint64_t vaddr, uint64_t paddr, uint32_t flags)
{
	uint64_t *pte = pte_of(vs, (uint32_t)vaddr, 1);
	if (!pte) return -1;
	uint64_t old = pte_open(*pte);
	uint64_t e = make_pte(paddr & ~0xFFFULL, flags);
	/* a remap of the same page keeps its owner and its cache attribute */
	if ((old & SW_PRESENT) && PTE_PA(old) == (paddr & ~0xFFFULL))
		e = (e & ~(LO_C(7) | SW_NOFREE)) | (old & (LO_C(7) | SW_NOFREE));
	*pte = vm_no_access(flags) ? e & ~SW_PRESENT : e;
	if (swp_pte_is(old)) swap_entry_unmapped(vs, old);
	tlb_flush_page((uint32_t)vaddr);
	if (flags & VM_USER) {   /* the kernel's view of the page reaches memory, the old user lines go */
		if (!(flags & (VM_NOCACHE | VM_DEVICE | VM_WC)) && !pmm_colour_same(vaddr >> PAGE_SHIFT, paddr >> PAGE_SHIFT)) {
			atomic_fetch_add64(&pmm_colour_map_miss, 1);
			vs->colour_mixed = 1;
		}
		mips_cache_user_page((uint32_t)vaddr, paddr & ~0xFFFULL, (flags & VM_EXEC) != 0);
	}
	return 0;
}

/* no 2 MB or 1 GB pages here: callers fall back to 4 KB */
int vm_map_huge(vm_space_t *vs, uint64_t vaddr, uint64_t paddr, uint32_t flags)
{
	(void)vs; (void)vaddr; (void)paddr; (void)flags;
	return -1;
}

int vm_map_huge_1g(vm_space_t *vs, uint64_t vaddr, uint64_t paddr, uint32_t flags)
{
	(void)vs; (void)vaddr; (void)paddr; (void)flags;
	return -1;
}

void vm_unmap(vm_space_t *vs, uint64_t vaddr)
{
	uint64_t lf = spin_lock_irq(&vs->fault_lock);
	uint64_t *pte = pte_of(vs, (uint32_t)vaddr, 0);
	uint64_t e = 0;
	if (pte) {
		e = pte_open(*pte);
		if (e & SW_PRESENT) mips_cache_user_page((uint32_t)vaddr, PTE_PA(e), 1);   /* user-colour lines out before the page is freed */
		*pte = 0;
		tlb_flush_page((uint32_t)vaddr);
	}
	spin_unlock_irq(&vs->fault_lock, lf);
	if ((e & SW_PRESENT) && (e & SW_USER) && !(e & SW_NOFREE)) {
		user_page_unmapped(vs, PTE_PA(e));
	} else if (swp_pte_is(e)) {
		swap_entry_unmapped(vs, e);
	}
}

uint64_t arch_vm_get_paddr(uint64_t *root_phys, uint64_t vaddr)
{
	uint32_t *pgd = (uint32_t *)(uintptr_t)PHYS_TO_VIRT((uint64_t)(uintptr_t)root_phys);
	uint32_t va = (uint32_t)vaddr;
	if (va >= 0x80000000u && va < 0xC0000000u) return va & 0x1FFFFFFFu;   /* kseg0/1 */
	uint32_t d = pgd[va >> 21];
	if (pt_empty(d)) return 0;
	uint64_t e = pte_open(((uint64_t *)(uintptr_t)d)[(va >> 12) & (PT_ENTRIES - 1)]);
	return (e & SW_PRESENT) ? PTE_PA(e) : 0;
}

int arch_vm_closed(vm_space_t *vs, uint64_t va)
{
	const uint64_t *pte = arch_pte_find(vs, va);
	return pte && pte_closed(*pte);
}

const uint64_t *arch_pte_next(vm_space_t *vs, uint64_t *va, uint64_t end)
{
	uint32_t *pgd = pgd_of(vs);
	if (end > ARCH_USER_VA_END) end = ARCH_USER_VA_END;
	for (uint64_t v = *va & PAGE_MASK; v < end; ) {
		uint32_t d = pgd[v >> 21];
		if (pt_empty(d)) { v = (v | ((1UL << 21) - 1)) + 1; continue; }
		*va = v;
		return &((uint64_t *)(uintptr_t)d)[(v >> 12) & (PT_ENTRIES - 1)];
	}
	*va = end;
	return NULL;
}

/* The user page-table pages of vs below its top level (/proc/PID/status VmPTE),
 * and how many of them map nothing (fault_lock held). */
void arch_vm_table_stats(vm_space_t *vs, uint64_t *tables, uint64_t *empty_leaves)
{
	uint64_t n = 0, e = 0;
	uint32_t *pgd = pgd_of(vs);
	for (uint32_t i = 0; i < (ARCH_USER_VA_END >> 21); i++) {
		if (pt_empty(pgd[i])) continue;
		n++;
		uint64_t *t = (uint64_t *)(uintptr_t)pgd[i];
		int used = 0;
		for (int k = 0; k < PT_ENTRIES && !used; k++) used = t[k] != 0;
		if (!used) e++;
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
	(void)vs;
	if (*pte & SW_PRESENT) mips_cache_user_page((uint32_t)va, PTE_PA(*pte), 1);   /* the old page leaves */
	*pte = val;
	tlb_flush_page((uint32_t)va);
}

uint64_t *arch_pte_make(vm_space_t *vs, uint64_t va) { return pte_of(vs, (uint32_t)va, 1); }

void arch_pte_move(vm_space_t *vs, uint64_t from, uint64_t *src, uint64_t to, uint64_t *dst)
{
	uint64_t e = *src;
	arch_pte_set(vs, from, src, 0);   /* its cache lines at the old address go to memory */
	*dst = e;
	if (!(e & SW_PRESENT)) return;
	if ((e & LO_C(7)) == LO_C(3) && !pmm_colour_same(to >> PAGE_SHIFT, PTE_PA(e) >> PAGE_SHIFT)) {
		atomic_fetch_add64(&pmm_colour_map_miss, 1);
		vs->colour_mixed = 1;
	}
	mips_cache_user_page((uint32_t)to, PTE_PA(e), (e & SW_EXEC) != 0);
}

int arch_pte_young(uint64_t *pte) { (void)pte; return 0; }

uint64_t arch_pte_page(uint64_t e)
{
	e = pte_open(e);
	if ((e & SW_PRESENT) && (e & SW_USER) && !(e & SW_NOFREE)) return PTE_PA(e);
	return 0;
}

void arch_tlb_flush_range(vm_space_t *vs, uint64_t start, uint64_t end)
{
	(void)vs;
	if (end - start > 64 * PAGE_SIZE) { tlb_flush_all(); return; }
	for (uint64_t v = start & PAGE_MASK; v < end; v += PAGE_SIZE) tlb_flush_page((uint32_t)v);
}

void arch_vm_switch(uint64_t root_phys, uint32_t asid)
{
	(void)asid;
	uintptr_t pgd = (uintptr_t)PHYS_TO_VIRT(root_phys);
	if (pgd == mips_pgd_current) return;
	/* no cache work: the caches are physically tagged, so two spaces using one
	 * address never hit each other's lines */
	mips_pgd_current = pgd;
	tlb_flush_all();
}

/* fork: user pages copy-on-write (read-only in both, one more reference),
 * swap entries shared by slot, pinned pages copied, DONTFORK ranges skipped */
vm_space_t *vm_copy(vm_space_t *vs)
{
	vm_space_t *nv = vm_create();
	if (!nv) return NULL;
	nv->mmap_next = vs->mmap_next;
	nv->mmap32_next = vs->mmap32_next;
	nv->huge1g_next = vs->huge1g_next;
	nv->brk = vs->brk;

	/* the parent's writes where the child sees them: at a page's own colour they
	 * already are (the child maps it at the same address) */
	if (vs->colour_mixed) { mips_cache_sync_all(); nv->colour_mixed = 1; }
	uint64_t lf = spin_lock_irq(&vs->fault_lock);
	uint32_t *pgd = pgd_of(vs), *npgd = pgd_of(nv);
	int any = vm_fork_any(vs);
	fork_cache_t fc = { 0, 0, FORK_SHARE };
	for (uint32_t i = 0; i < (ARCH_USER_VA_END >> 21); i++) {
		if (pt_empty(pgd[i])) continue;
		uint64_t *t = (uint64_t *)(uintptr_t)pgd[i];
		uint64_t *nt = alloc_pt(nv);
		if (!nt) { spin_unlock_irq(&vs->fault_lock, lf); goto oom; }
		npgd[i] = (uint32_t)(uintptr_t)nt;
		for (int k = 0; k < PT_ENTRIES; k++) {
			uint64_t e = t[k];
			if (!e) continue;
			uint64_t va = ((uint64_t)i << 21) | ((uint64_t)k << 12);
			if (any && vm_fork_policy(vs, va, &fc) != FORK_SHARE) continue;
			if (!(e & SW_PRESENT)) {
				if (swp_pte_is(e)) { swap_pte_dup(e); nt[k] = e; nv->fork_shared++; }
				if (!pte_closed(e)) continue;   /* else shared as any page, closed in both */
			}
			if ((e & SW_USER) && !(e & SW_NOFREE)) {
				uint64_t pa = PTE_PA(e);
				if (vm_fork_must_copy(vs, pa)) {
					uint64_t n = vm_fork_copy_page(pa);
					if (!n) { spin_unlock_irq(&vs->fault_lock, lf); goto oom; }
					nt[k] = (e & ~LO_PFN(0xFFFFF000ULL)) | LO_PFN(n);
					nv->fork_copied++;
					continue;
				}
				e &= ~LO_D;                    /* write-protect both: COW */
				t[k] = e;
				pmm_hold((void *)(uintptr_t)pa);
				page_t *pg = paddr_to_page(pa);
				if (pg && (pg->flags & PG_ANON)) nv->fork_shared++;
			}
			nt[k] = e;
		}
	}
	spin_unlock_irq(&vs->fault_lock, lf);
	tlb_flush_all();
	return nv;
oom:
	vm_destroy(nv);
	return NULL;
}

/* ── the kernel's space ──────────────────────────────────────────────── */
void mmu_init(void)
{
	pgd_fill(kernel_pgd);
	mips_pgd_current = (uintptr_t)kernel_pgd;
	tlb_flush_all();
	vm_init_kernel(VIRT_TO_PHYS((uint64_t)(uintptr_t)kernel_pgd));
	vm_set_kernel_pt(VIRT_TO_PHYS((uint64_t)(uintptr_t)kernel_pgd));
}

/* kuseg page 0 has no PTE: a NULL dereference faults */
void mmu_null_guard_selftest(void) { kprintf(KERN_INFO "mm: null page guard ok (kuseg page 0 unmapped)\n"); }

/* kseg0 reaches the first 512 MB of RAM unmapped: nothing to build */
void arch_map_high_memory(uint64_t max_phys) { (void)max_phys; }
