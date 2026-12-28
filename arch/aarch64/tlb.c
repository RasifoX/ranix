/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Which CPUs may hold an address space's translations, and dropping them.
 *
 * A user page's TLB entry carries its space's ASID, so a CPU keeps it while other
 * spaces run. ASIDs are few (8 bits) and nobody hands them out: each space has a
 * tag, a number no other space ever had, its ASID is that number modulo 256, and
 * each CPU remembers the tag it last loaded under each ASID. Another tag under the
 * same ASID drops the ASID's entries on that CPU first. So any number of spaces
 * can live, one that ends costs no flush, and there is no lock.
 *
 * tlb_cpu in a space says who may hold entries under its tag: nobody yet, one CPU,
 * or several. A change to a space that only this CPU holds is flushed here, with
 * no broadcast: every process with one thread. If such a space was on other CPUs
 * before, it takes a new tag and keeps its ASID, and a CPU it comes back to finds
 * the old tag and drops what it kept. With threads on several CPUs the flush is
 * broadcast; the hardware carries it, no CPU is interrupted.
 *
 * The order that makes this safe: a CPU marks the space before it loads the tables,
 * and whoever changes an entry looks at the mark after the change. With a full
 * barrier on both sides either the mark is seen, or the walk sees the change. */
#include <asm/tlb.h>
#include <asm/mmu.h>
#include <kernel/hal.h>
#include <kernel/irq.h>
#include <kernel/mm/mmu.h>
#include <kernel/proc.h>
#include <kernel/bug.h>
#include <kernel/mm/heap.h>
#include <kernel/sync.h>

#define ASIDS           256
#define TTBR_ASID_SHIFT 48
#define TTBR_ASID       (0xFFFFUL << TTBR_ASID_SHIFT)
#define TTBR_ROOT       0x0000FFFFFFFFF000UL
#define TLBI_VA_MASK    ((1UL << 44) - 1)     /* VA[55:12]; above it a level hint and the ASID */

/* A batch above this many pages drops the whole space instead: refilling a TLB
 * costs less than that many broadcasts, each of which every CPU answers. */
#define FLUSH_PAGES_MAX 16

/* What a CPU has loaded while it runs no user space: nothing is mapped in it.
 * It goes in under the ASID that is loaded, so the space that was there keeps
 * its entries for when it comes back, which after an idle spell it mostly does. */
static uint64_t no_user_l0[512] __attribute__((aligned(4096)));

static uint64_t (*held)[ASIDS];   /* held[cpu][asid]: the tag loaded last under it, 0: none */
static uint64_t last_tag;

static inline uint64_t ttbr0_get(void)
{
	uint64_t v;
	__asm__ volatile("mrs %0, ttbr0_el1" : "=r"(v));
	return v;
}

static inline void ttbr0_set(uint64_t root, uint64_t asid_bits)
{
	__asm__ volatile("msr ttbr0_el1, %0\n isb" :: "r"(root | asid_bits) : "memory");
}

static inline uint64_t asid_bits(uint32_t asid) { return (uint64_t)asid << TTBR_ASID_SHIFT; }

static inline uint64_t tlbi_arg(uint32_t asid, uint64_t va)
{
	return asid_bits(asid) | (va >> 12 & TLBI_VA_MASK);
}

/* one more than any before: 64 bits do not come round */
static uint64_t new_tag(void) { return __atomic_add_fetch(&last_tag, 1, __ATOMIC_RELAXED); }

void tlb_new_space(vm_space_t *vs)
{
	vs->tlb_tag = new_tag();
	vs->asid = (uint32_t)(vs->tlb_tag % ASIDS);
	vs->tlb_cpu = TLB_NOBODY;
}

/* The CPUs' memory of tags, before the others start. Without it (no memory)
 * every load of a space flushes. */
int tlb_cpus_init(int ncpus)
{
	held = kmalloc((size_t)ncpus * sizeof(*held));   /* zeroed */
	return held ? 0 : -1;
}

/* After a change to vs's tables: may a CPU other than this one still use what was
 * there? When vs's only user runs here, nobody can: what other CPUs kept is from
 * before, and a new tag makes them drop it should vs come back to them.
 * Interrupts off. */
static int held_elsewhere(vm_space_t *vs)
{
	int me = (int)arch_get_cpu_ctx()->cpu_id;
	__asm__ volatile("dsb ish" ::: "memory");
	int by = __atomic_load_n(&vs->tlb_cpu, __ATOMIC_RELAXED);
	if (by == TLB_NOBODY || by == me) return 0;
	if (vs->refcount > 1 || (ttbr0_get() & TTBR_ROOT) != (uint64_t)vs->root) return 1;
	vs->tlb_tag = new_tag();
	if (held) held[me][vs->asid] = vs->tlb_tag;
	vs->tlb_cpu = me;
	return 0;
}

/* Kernel addresses are the same in every space, and any CPU may hold them. */
static void drop_kernel(uint64_t va)
{
	__asm__ volatile("dsb ishst\n tlbi vaale1is, %0\n dsb ish\n isb"
	                 :: "r"(tlbi_arg(0, va)) : "memory");
}

void tlb_drop(vm_space_t *vs, uint64_t va)
{
	if (va >= ARCH_KERNEL_VA_MIN) { drop_kernel(va); return; }
	uint64_t f = irq_save();
	uint64_t arg = tlbi_arg(vs->asid, va);
	if (held_elsewhere(vs))
		__asm__ volatile("tlbi vale1is, %0\n dsb ish\n isb" :: "r"(arg) : "memory");
	else
		__asm__ volatile("tlbi vale1, %0\n dsb nsh\n isb" :: "r"(arg) : "memory");
	irq_restore(f);
}

void tlb_drop_here(vm_space_t *vs, uint64_t va)
{
	if (va >= ARCH_KERNEL_VA_MIN) { drop_kernel(va); return; }
	uint64_t f = irq_save();
	(void)held_elsewhere(vs);     /* a new tag, when nobody needs a broadcast */
	__asm__ volatile("tlbi vale1, %0\n dsb nsh\n isb" :: "r"(tlbi_arg(vs->asid, va)) : "memory");
	irq_restore(f);
}

void tlb_drop_space(vm_space_t *vs)
{
	uint64_t f = irq_save();
	uint64_t arg = asid_bits(vs->asid);
	if (held_elsewhere(vs))
		__asm__ volatile("tlbi aside1is, %0\n dsb ish\n isb" :: "r"(arg) : "memory");
	else
		__asm__ volatile("tlbi aside1, %0\n dsb nsh\n isb" :: "r"(arg) : "memory");
	irq_restore(f);
}

/* What tlb_drop_here left for the other CPUs: [start, end), or all of vs when it
 * is empty. */
void arch_tlb_flush_range(vm_space_t *vs, uint64_t start, uint64_t end)
{
	uint64_t f = irq_save();
	if (held_elsewhere(vs)) {
		/* pages that moved may still be reached by their old addresses (vm.h) */
		if (__atomic_load_n(&vs->tlb_moved, __ATOMIC_ACQUIRE)) start = end = 0;
		if (end <= start || end - start > FLUSH_PAGES_MAX * PAGE_SIZE) {
			__asm__ volatile("tlbi aside1is, %0" :: "r"(asid_bits(vs->asid)) : "memory");
		} else {
			for (uint64_t va = start & PAGE_MASK; va < end; va += PAGE_SIZE)
				__asm__ volatile("tlbi vale1is, %0" :: "r"(tlbi_arg(vs->asid, va)) : "memory");
		}
		__asm__ volatile("dsb ish\n isb" ::: "memory");
	}
	irq_restore(f);
}

/* The boot tables map low addresses for all of the kernel (kernel_l0), and those
 * entries carry no ASID: the first user space a CPU loads must not meet them. */
static void leave_boot_tables(uint64_t now)
{
	if ((now & TTBR_ROOT) != (uint64_t)kernel_l0) return;
	ttbr0_set(VIRT_TO_PHYS((uint64_t)no_user_l0), 0);
	__asm__ volatile("tlbi vmalle1\n dsb nsh\n isb" ::: "memory");
}

/* This CPU may hold entries of vs from now on. */
static void mark_held(vm_space_t *vs, int me)
{
	int by = __atomic_load_n(&vs->tlb_cpu, __ATOMIC_RELAXED);
	if (by == me || by == TLB_SEVERAL) return;
	int nobody = TLB_NOBODY;
	if (!__atomic_compare_exchange_n(&vs->tlb_cpu, &nobody, me, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
		__atomic_store_n(&vs->tlb_cpu, TLB_SEVERAL, __ATOMIC_RELAXED);
	__asm__ volatile("dsb ish" ::: "memory");
}

/* Load the running task's space, or none when it has no space (a kernel thread,
 * an exiting task). */
void arch_vm_switch(uint64_t root_phys, uint32_t asid)
{
	uint64_t f = irq_save();
	uint64_t now = ttbr0_get(), none = VIRT_TO_PHYS((uint64_t)no_user_l0);
	process_t *p = task_current();
	vm_space_t *vs = p ? p->vm : NULL;
	if (!vs) {
		/* the boot task needs the boot tables until its first user space */
		if ((now & TTBR_ROOT) != (uint64_t)kernel_l0) ttbr0_set(none, now & TTBR_ASID);
		goto out;
	}
	KASSERT((uint64_t)vs->root == root_phys && vs->asid == asid);
	if ((now & TTBR_ROOT) == root_phys) goto out;    /* a live space's root page is nobody else's */

	int me = (int)arch_get_cpu_ctx()->cpu_id;
	leave_boot_tables(now);
	mark_held(vs, me);
	if (!held || held[me][asid] != vs->tlb_tag) {
		/* not while its ASID is loaded: a walk could bring an entry back */
		if ((now & TTBR_ASID) == asid_bits(asid)) ttbr0_set(none, asid_bits(asid));
		__asm__ volatile("tlbi aside1, %0\n dsb nsh\n isb" :: "r"(asid_bits(asid)) : "memory");
		if (held) held[me][asid] = vs->tlb_tag;
	}
	ttbr0_set(root_phys, asid_bits(asid));
out:
	irq_restore(f);
}
