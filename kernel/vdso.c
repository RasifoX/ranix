/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* vDSO kernel side: copy the built vDSO image into physical pages, map it (and
 * the shared vvar timekeeping page below it) into every process at exec, and
 * refresh vvar from the timer tick. The user-space half is vdso/vdso.c; the
 * layout contract (vvar right below the image, struct vdso_vvar) is uapi/vdso.h. */
#include <kernel/board.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/vm.h>
#include <kernel/proc.h>   /* vma_add_space */
#include <kernel/vfs.h>    /* VMA_* */
#include <kernel/tick.h>
#include <kernel/kprintf.h>
#include <uapi/vdso.h>
#include <asm/mmu.h>


#include "vdso_image.h"   /* generated: vdso_image[], vdso_image_len */
#include <kernel/time.h>
#include <kernel/lib/string.h>
#include <kernel/hal.h>
#include <kernel/vdso.h>
#include <kernel/sleep.h>

#define VDSO_MAXPG 4

static uint64_t            vvar_phys;
static struct vdso_vvar   *vvar_k;            /* kernel-side view of vvar */
static uint64_t            vdso_phys[VDSO_MAXPG];
static int                 vdso_npg;
static uint32_t            cnt_mult, cnt_shift, cnt_valid;
uint32_t                   vdso_timens_used;   /* once set, monotonic clocks take the syscall */
static volatile int        vdso_asleep;
static void vdso_refresh(void);

/* kernel/suspend.c: around the sleep, the vDSO falls back to the system call */
void vdso_sleep(int asleep) { vdso_asleep = asleep; vdso_refresh(); }

static void vdso_update(void);
static void vdso_refresh(void);

void vdso_init(void)
{
	/* at the colours of the addresses they are mapped at: the tick's stores to
	 * vvar reach every task through a D-cache indexed by virtual address
	 * (pmm_alloc_colour) */
	void *p = pmm_alloc_colour(PMM_KEY_VA(ARCH_VVAR_BASE));
	if (!p) return;
	vvar_phys = (uint64_t)p;
	vvar_k = (struct vdso_vvar *)PHYS_TO_VIRT(vvar_phys);
	memset(vvar_k, 0, PAGE_SIZE);

	vdso_npg = (int)((vdso_image_len + PAGE_SIZE - 1) / PAGE_SIZE);
	if (vdso_npg > VDSO_MAXPG) vdso_npg = VDSO_MAXPG;
	for (int i = 0; i < vdso_npg; i++) {
		void *q = pmm_alloc_colour(PMM_KEY_VA(ARCH_VVAR_BASE + VDSO_VVAR_SIZE + (uint64_t)i * PAGE_SIZE));
		if (!q) { vvar_phys = 0; return; }
		vdso_phys[i] = (uint64_t)q;
		uint8_t *dst = (uint8_t *)PHYS_TO_VIRT(vdso_phys[i]);
		unsigned long off = (unsigned long)i * PAGE_SIZE;
		unsigned long n = vdso_image_len - off;
		if (n > PAGE_SIZE) n = PAGE_SIZE;
		memcpy(dst, vdso_image + off, n);
		if (n < PAGE_SIZE) memset(dst + n, 0, PAGE_SIZE - n);
	}

	/* the arch's user-readable counter, when it has one it trusts: the vDSO
	 * turns a count delta into ns as (delta * mult) >> shift */
	{
		uint32_t m = 0, sh = 0;
		cnt_valid = arch_vdso_counter(&m, &sh) == 0;
		cnt_mult = m; cnt_shift = sh;
	}

	vdso_update();
	tick_register(vdso_update);
}

/* Put the vDSO image (r-x) and the vvar page below it (r--) into a new space,
 * above its stack, where no heap or mapping grows to: regions like any other,
 * so a mapping made elsewhere never lands on them and /proc/PID/maps shows
 * them. The pages go in here, as every program's start reads the image; one
 * dropped later (MADV_DONTNEED, PROT_NONE) comes back by vdso_page.
 * vvar is the kernel's page: no mprotect makes it writable. 0 or -ENOMEM: a
 * program may need the image (its signal trampoline), so none starts without
 * it, unless this kernel has none for anyone. */
int vdso_map(vm_space_t *vm)
{
	uint64_t vvar = ARCH_VVAR_BASE, image = vvar + VDSO_VVAR_SIZE;
	if (!vvar_phys) return 0;
	if (vma_add_space(vm, vvar, VDSO_VVAR_SIZE, VMA_VDSO | VMA_USER | VMA_READ | VMA_NOWRITE | VMA_DONTDUMP, 0) ||
	    vma_add_space(vm, image, (uint64_t)vdso_npg * PAGE_SIZE, VMA_VDSO | VMA_USER | VMA_READ | VMA_EXEC, VDSO_VVAR_SIZE))
		return -ENOMEM;
	vm_map(vm, vvar, vvar_phys, VM_USER | VM_READ | VM_NOFREE);
	for (int i = 0; i < vdso_npg; i++)
		vm_map(vm, image + (uint64_t)i * PAGE_SIZE, vdso_phys[i], VM_USER | VM_READ | VM_EXEC | VM_NOFREE);
	vm->vdso = image;
	return 0;
}

uint64_t vdso_page(uint64_t off)
{
	if (off < VDSO_VVAR_SIZE) return vvar_phys;
	off = (off - VDSO_VVAR_SIZE) / PAGE_SIZE;
	return off < (uint64_t)vdso_npg ? vdso_phys[off] : 0;
}

#if defined(ARCH_VDSO_SIGRETURN) && !defined(VDSO_SIGRETURN_OFF)
#error "the vDSO image lacks the signal trampoline this arch's handlers return through"
#endif
uint64_t vdso_sigreturn(const vm_space_t *vs)
{
#ifdef VDSO_SIGRETURN_OFF   /* from the image's symbol table, by the build */
	return vs->vdso ? vs->vdso + VDSO_SIGRETURN_OFF : 0;
#else
	(void)vs;
	return 0;
#endif
}

int vdso_vvar_page(uint64_t pa) { return vvar_phys && pa == vvar_phys; }

static inline uint64_t hw_counter(void) { return arch_counter(); }

/* Push a fresh vvar immediately — called when the kernel steps the clock
 * (settimeofday/clock_settime/adjtimex) or a time namespace offset is set, so
 * the vDSO doesn't serve a stale base until the next update. It must not skip
 * like the tick does: with a counter the tick refreshes only every 10th time,
 * and a clock_settime read back at once got the old wall clock (c-rtc), a child
 * in a new time namespace the plain monotonic one (c-time-ns). Under KVM that
 * stayed hidden while the vDSO was off for want of a TSC (kvm-clock). */
void vdso_time_changed(void) { vdso_refresh(); }

/* Refresh vvar under a seqlock (odd seq = update in progress). vdso_update runs
 * both as a timer-tick callback and from the clock-setting syscalls (via
 * vdso_time_changed); serialize the two writers under vdso_lock so a nested
 * (aarch64) or cross-CPU update can't drive seq back to even mid-write and let a
 * vDSO reader validate a torn mix of two updates. */
static spinlock_t vdso_lock = SPINLOCK_INIT;
static void vdso_update(void)            /* the tick callback */
{
	/* between updates the counter carries it; without one, every tick counts */
	if (cnt_valid && kernel_ticks % (TIMER_HZ / 100)) return;
	vdso_refresh();
}

static void vdso_refresh(void)
{
	if (!vvar_k) return;
	uint64_t f = spin_lock_irq(&vdso_lock);
	uint64_t cnt = hw_counter();
	int64_t ms, mn, rs, rn;
	/* the base count and the clock from the same counter read where the arch
	 * can say what the clock was at that count: read again, anything between
	 * the two (an SMI, ~16 us) stayed in this whole period's clock */
	uint64_t ns = cnt_valid ? arch_counter_ns(cnt) : 0;
	if (!ns) {
		/* No counter: the clock now. Only readers without side effects under this
		 * lock: ranix_walltime applies a due leap second, and a leap second
		 * refreshes the vDSO, so it came back here for the lock this CPU held
		 * (panic on a CPU without an invariant TSC, QEMU Penryn, c-ntp). The leap
		 * itself is applied by the realtime readers and the timer service, and
		 * refreshes the vDSO from there. */
		ranix_monotime(&ms, &mn);
		ns = (uint64_t)ms * 1000000000ULL + (uint64_t)mn;
	}
	ranix_times_at(ns, &ms, &mn, &rs, &rn);

	vvar_k->seq++;                       /* → odd */
	__asm__ volatile("" ::: "memory");
	vvar_k->cnt_base  = cnt;
	vvar_k->cnt_mult  = cnt_mult;
	vvar_k->cnt_shift = cnt_shift;
	vvar_k->cnt_valid = cnt_valid;
	vvar_k->timens_used = vdso_timens_used;
	vvar_k->mono_sec  = ms; vvar_k->mono_nsec = mn;
	vvar_k->real_sec  = rs; vvar_k->real_nsec = rn;
	int64_t bs, bn;
	clock_boot_offset(&bs, &bn);
	vvar_k->boot_off_sec = bs; vvar_k->boot_off_nsec = bn;
	/* asleep: the counter is about to be reset (S3) or re-anchored, so the vDSO
	 * takes the system call until the first refresh after the resume */
	if (vdso_asleep) vvar_k->cnt_valid = 0;
	__asm__ volatile("" ::: "memory");
	vvar_k->seq++;                       /* → even */
	spin_unlock_irq(&vdso_lock, f);
}
