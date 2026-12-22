/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Memory before the page allocator, and the hand-over to it
 * (include/kernel/mm/bootmem.h). */
#include <kernel/mm/bootmem.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/hugetlb.h>
#include <kernel/mm/mmu.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/vm.h>
#include <kernel/cmdline.h>
#include <kernel/fdt.h>
#include <kernel/init.h>
#include <kernel/kprintf.h>
#include <kernel/lib/memranges.h>
#include <kernel/lib/string.h>
#include <kernel/pstore.h>

_Static_assert(MEMRANGES_PAGE == PAGE_SIZE, "the boot allocator cuts whole pages");

static memranges_t free_ram;
static uint64_t reach;   /* bootmem_take stays below it */

static uint64_t page_up(uint64_t a) { return (a + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1); }

void bootmem_add(uint64_t base, uint64_t size)     { memranges_add(&free_ram, base, size); }
void bootmem_reserve(uint64_t base, uint64_t size) { memranges_cut(&free_ram, base, size); }
uint64_t bootmem_take(uint64_t bytes)              { return memranges_take(&free_ram, bytes, reach); }
uint64_t bootmem_left(void)                        { return memranges_bytes(&free_ram); }

void *bootmem_alloc(uint64_t bytes)
{
	uint64_t pa = bootmem_take(bytes);
	if (!pa) return NULL;
	void *va = (void *)PHYS_TO_VIRT(pa);
	memset(va, 0, (size_t)page_up(bytes));
	return va;
}

__attribute__((weak)) uint64_t arch_bootmem_reach(void) { return ~0ULL; }
__attribute__((weak)) void arch_bootmem_low(uint64_t ram) { (void)ram; }

static void add_ram(uint64_t b, uint64_t s, void *ud) { (void)ud; bootmem_add(b, s); }

/* How many 1 GB hugepages ranix.hugepages1g=N asks for (0..8). */
static int hugepages_1g_wanted(void)
{
	int hp_want = 0;
	char b[4];
	if (cmdline_get("ranix.hugepages1g", b, sizeof(b)))
		for (char *c = b; *c >= '0' && *c <= '9' && hp_want < 8; c++)
			hp_want = hp_want * 10 + (*c - '0');
	return hp_want > 8 ? 8 : hp_want;
}

/* 1 GB-aligned blocks off the top of the largest free range for the 1 GB page
 * pool, at least 512 MB of that range left. Nothing unless ranix.hugepages1g=N
 * asks: a pool nobody uses took 4 GB of an 8 GB laptop. Without it a 1 GB mmap
 * returns ENOMEM. */
static void carve_1g_pool(void)
{
	int want = hugepages_1g_wanted(), n = 0, big = 0;
	memranges_t *m = &free_ram;
	if (!want || !m->n) return;
	for (int i = 1; i < m->n; i++)
		if (m->r[i].hi - m->r[i].lo > m->r[big].hi - m->r[big].lo) big = i;
	uint64_t pool = m->r[big].hi & HUGE_1G_MASK;     /* exclusive top, walked down */
	while (n < want && pool >= HUGE_1G_SIZE && pool - HUGE_1G_SIZE >= m->r[big].lo + (512UL << 20)) {
		pool -= HUGE_1G_SIZE;
		n++;
	}
	if (!n) return;
	hugetlb_1g_reserve(pool, n);
	bootmem_reserve(pool, (uint64_t)n * HUGE_1G_SIZE);
}

/* Persistent log: keep its fixed RAM region away from the allocator. It must
 * survive this boot's use of memory or the next boot reads garbage. */
static void keep_pstore(uint64_t kernel_end)
{
	uint64_t base, size, had = bootmem_left();
	if (pstore_region(kernel_end, &base, &size)) return;
	bootmem_reserve(base, size);
	if (had - bootmem_left() == size) return;
	/* part of it was taken before (the 1 GB pool) */
	kprintf(KERN_WARN "pstore: region lost to a reservation, no persistent log\n");
	pstore_cancel();
}

/* Round-trip + liveness check on the top RAM page: PHYS_TO_VIRT/VIRT_TO_PHYS
 * must invert (catches a mis-set direct-map base, e.g. x86's text-vs-dmap
 * boundary), and the direct-map VA must actually resolve through the kernel
 * page tables — i.e. arch_map_high_memory really mapped the top of RAM. */
static void check_top(uint64_t end)
{
	uint64_t top = (end - PAGE_SIZE) & PAGE_MASK;
	uint64_t va  = PHYS_TO_VIRT(top);
	if (VIRT_TO_PHYS(va) != top)
		kprintf(KERN_ERR "mm: phys_to_virt round-trip failed for phys %p\n", (void *)top);
	uint64_t resolved = arch_vm_get_paddr(kernel_vm_space->root, va);
	if (resolved != top)
		kprintf(KERN_ERR "mm: top of ram phys %p not mapped (got %p)\n",
		        (void *)top, (void *)resolved);
}

void setup_physical_memory(uint64_t fb_phys, uint64_t fb_size, board_config_t *cfg)
{
	board_foreach_mem_region(add_ram, NULL);
	if (!free_ram.n) bootmem_add(cfg->mem_base, cfg->mem_size);
	if (!free_ram.n) kpanic("no usable memory");
	int regions = free_ram.n;
	uint64_t end = free_ram.r[regions - 1].hi, ram = bootmem_left();

	/* the kernel, and all below it but what the architecture gives back */
	uint64_t kernel_end = page_up((uint64_t)(uintptr_t)&__kernel_phys_end), rsv; uint32_t rsv_sz;
	bootmem_reserve(0, kernel_end);
	arch_bootmem_low(ram);
	bootmem_reserve(fb_phys, fb_size);
	uint64_t had = bootmem_left(), at0 = boot_initrd_start & ~(uint64_t)(PAGE_SIZE - 1);
	bootmem_reserve(boot_initrd_start, boot_initrd_size);
	boot_initrd_in_ram = had - bootmem_left() == page_up(boot_initrd_start + boot_initrd_size) - at0;
	bootmem_reserve(fdt_get_phys(), fdt_get_size());
	board_get_reserved(&rsv, &rsv_sz);   /* the boot loader's information, on x86_64 */
	bootmem_reserve(rsv, rsv_sz);
	carve_1g_pool();
	keep_pstore(kernel_end);

	reach = arch_bootmem_reach();
	arch_map_high_memory(end);           /* its tables come from here */
	reach = ~0ULL;
	check_top(end);

	uint64_t meta = pmm_map_size(end), at = bootmem_take(meta);
	if (!at) kpanic("no memory for the page array");
	pmm_init(at, end);
	uint64_t left = bootmem_left(), lost = free_ram.lost;
	for (int i = 0; i < free_ram.n; i++) pmm_free_region(free_ram.r[i].lo, free_ram.r[i].hi - free_ram.r[i].lo);
	free_ram.n = 0;

	klog_grow();
	if (lost) kprintf(KERN_WARN "mm: RAM in more than %d pieces, %llu KB not used\n", MEMRANGES, (unsigned long long)(lost >> 10));
	kprintf(KERN_INFO "mm: %d MB in %d regions, %llu KB free, page array %llu KB\n", (int)(ram >> 20), regions,
	        (unsigned long long)(left >> 10), (unsigned long long)(meta >> 10));
}
