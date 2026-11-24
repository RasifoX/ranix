/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* kexec on MIPS32: the plan for kexec_stub (every page's destination and
 * source, the caches' sizes, the entry and its arguments) is written to pages
 * outside every destination, the stub is copied next to it, and the jump goes
 * there. Destinations must be in kseg0's reach (the first 512 MiB).
 *
 * The new kernel's arguments: a segment that starts with 'RNXA' and four
 * words carries a0..a3 (Ranix's MIPS boot: initramfs, its size, command line,
 * 'RNXB'); it is not copied anywhere. Without one, a0..a3 are 0. */
#include <kernel/kexec.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/mmu.h>
#include <kernel/lib/string.h>
#include <kernel/kprintf.h>
#include <asm/arch.h>

#define KSEG0(pa) (0x80000000u | (uint32_t)(pa))
#define ARGS_MAGIC 0x524E5841u          /* "RNXA" */


int arch_kexec_supported(void) { return 1; }
int arch_kexec_dest_ok(uint64_t mem, uint64_t len) { return mem + len <= 0x20000000u; }

static int is_args(const kexec_seg_t *s)
{
	const uint32_t *w = (const uint32_t *)(uintptr_t)KSEG0(s->pages[0]);
	return w[0] == ARGS_MAGIC;
}

static int clashes(const kexec_image_t *img, uint64_t pa, uint64_t len)
{
	for (int i = 0; i < img->nseg; i++)
		if (pa < img->seg[i].mem + img->seg[i].memsz && img->seg[i].mem < pa + len) return 1;
	return 0;
}

/* contiguous pages (2^order) outside every destination; nothing is freed:
 * this kernel ends right after */
static uint32_t safe_block(const kexec_image_t *img, int order)
{
	for (int tries = 0; tries < 256; tries++) {
		uint64_t pa = (uint64_t)(uintptr_t)buddy_alloc(order);
		if (!pa) return 0;
		if (!clashes(img, pa, (uint64_t)PAGE_SIZE << order)) return (uint32_t)pa;
	}
	return 0;
}

void arch_kexec_jump(const kexec_image_t *img)
{
	uint32_t pages = 0, args[4] = {0, 0, 0, 0};
	for (int i = 0; i < img->nseg; i++) {
		if (is_args(&img->seg[i])) {
			const uint32_t *w = (const uint32_t *)(uintptr_t)KSEG0(img->seg[i].pages[0]);
			memcpy(args, w + 1, sizeof args);
			continue;
		}
		pages += (uint32_t)(img->seg[i].memsz / PAGE_SIZE);
	}
	uint32_t bytes = 40 + pages * 8, order = 0;
	while (((uint32_t)PAGE_SIZE << order) < bytes) order++;
	uint32_t plan_pa = safe_block(img, (int)order), stub_pa = safe_block(img, 0);
	if (!plan_pa || !stub_pa) {
		kprintf(KERN_ERR "kexec: no memory outside the new kernel's place, halting\n");
		for (;;) ;
	}
	uint32_t *plan = (uint32_t *)(uintptr_t)KSEG0(plan_pa);
	plan[0] = pages;
	mips_cache_geometry(&plan[1], &plan[2], &plan[3], &plan[4]);
	plan[5] = (uint32_t)img->entry;
	memcpy(&plan[6], args, sizeof args);
	uint32_t *pair = &plan[10];
	for (int i = 0; i < img->nseg; i++) {
		if (is_args(&img->seg[i])) continue;
		for (uint64_t p = 0; p < img->seg[i].memsz / PAGE_SIZE; p++) {
			*pair++ = KSEG0(img->seg[i].mem + p * PAGE_SIZE);
			*pair++ = KSEG0(img->seg[i].pages[p]);
		}
	}
	size_t stub_len = (size_t)(kexec_stub_end - kexec_stub);
	memcpy((void *)(uintptr_t)KSEG0(stub_pa), kexec_stub, stub_len);
	arch_sync_icache(KSEG0(stub_pa), stub_len);   /* the stub's bytes are code now */
	arch_clean_dcache(KSEG0(plan_pa), bytes);
	void (*go)(uint32_t *) = (void (*)(uint32_t *))(uintptr_t)KSEG0(stub_pa);
	go(plan);
	for (;;) ;
}
