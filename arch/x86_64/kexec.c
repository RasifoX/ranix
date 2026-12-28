/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* kexec on x86_64. The new kernel is entered as Linux's kexec enters one:
 * 64-bit mode, interrupts off, all memory mapped at its own address, on the
 * boot CPU; the other CPUs wait for a start-up IPI. What the kernel wants
 * besides (registers, a GDT, 32-bit mode) is up to the image's own first code.
 *
 * The copy runs from a page outside every destination (kexec_stub.S), on page
 * tables made here, also outside: nothing it needs is overwritten by it. */
#include <kernel/kexec.h>
#include <kernel/errno.h>
#include <kernel/hal.h>
#include <kernel/kprintf.h>
#include <kernel/lib/string.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/mmu.h>
#include <kernel/pci.h>
#include <kernel/sleep.h>
#include <kernel/smp.h>
#include <asm/arch.h>
#include <asm/bootinfo.h>
#include <asm/cpu.h>
#include <asm/io.h>
#include <asm/kvm.h>
#include <asm/mmu.h>

#define GB        (1ULL << 30)
#define MAP_MAX   (512 * GB)              /* what one PDPT maps */
#define PAIRS     255                     /* (destination, source) in one list page */



static uint64_t plan_top, plan_list, plan_stub;

/* without CONFIG_SUSPEND nobody parks; INIT stops the CPUs all the same */
__attribute__((weak)) int arch_sleep_park_cpus(int kind) { (void)kind; return 0; }

int arch_kexec_supported(void) { return 1; }

struct cover { uint64_t at; int moved; };
static void cover_cb(uint64_t base, uint64_t len, void *ud)
{
	struct cover *c = ud;
	if (c->at >= base && c->at < base + len) { c->at = base + len; c->moved = 1; }
}

/* a destination is RAM from end to end, and in the map the copy runs on */
int arch_kexec_dest_ok(uint64_t mem, uint64_t len)
{
	struct cover c = { mem, 1 };
	if (mem + len > MAP_MAX) return 0;
	while (c.at < mem + len && c.moved) {
		c.moved = 0;
		boot_ram_foreach(cover_cb, &c);
	}
	return c.at >= mem + len;
}

static uint64_t *va(uint64_t pa) { return (uint64_t *)PHYS_TO_VIRT(pa); }

/* a zeroed page outside every destination; the ones inside are kept until the
 * end, so that the next try is another page: this kernel ends right after */
static uint64_t safe_page(const kexec_image_t *img)
{
	for (;;) {
		uint64_t pa = (uint64_t)(uintptr_t)buddy_alloc(0);
		int hit = 0;
		if (!pa || pa >= MAP_MAX) return 0;
		for (int i = 0; i < img->nseg; i++)
			if (pa < img->seg[i].mem + img->seg[i].memsz && img->seg[i].mem < pa + PAGE_SIZE) hit = 1;
		if (hit) continue;
		memset(va(pa), 0, PAGE_SIZE);
		return pa;
	}
}

static void top_cb(uint64_t base, uint64_t len, void *ud)
{
	uint64_t *top = ud;
	if (base + len > *top) *top = base + len;
}

/* 0..top at its own address, writable and executable */
static uint64_t identity(const kexec_image_t *img)
{
	uint32_t a = 0x80000001u, b, c = 0, d;
	__asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
	uint64_t top = 4 * GB, pdpt = safe_page(img);
	boot_ram_foreach(top_cb, &top);
	if (top > MAP_MAX) top = MAP_MAX;
	if (!pdpt) return 0;
	for (uint64_t g = 0; g * GB < top; g++) {
		if (d & (1u << 26)) { va(pdpt)[g] = g * GB | 0x83; continue; }
		uint64_t pd = safe_page(img);
		if (!pd) return 0;
		for (uint64_t i = 0; i < 512; i++) va(pd)[i] = (g * GB + (i << 21)) | 0x83;
		va(pdpt)[g] = pd | 3;
	}
	return pdpt;
}

/* The tables: low half the identity map, high half this kernel's own, which
 * still runs when they are loaded. */
static uint64_t make_tables(const kexec_image_t *img)
{
	uint64_t cr3;
	__asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
	const uint64_t *now = va(cr3 & 0x000ffffffffff000ULL);
	uint64_t pdpt = identity(img), top = safe_page(img), low = top;
	if (!pdpt || !top) return 0;
	for (int i = 256; i < 512; i++) va(top)[i] = now[i];
	if (arch_vm_la57()) {
		low = safe_page(img);
		if (!low) return 0;
		va(top)[0] = low | 3;
	}
	va(low)[0] = pdpt | 3;
	return top;
}

static uint64_t make_list(const kexec_image_t *img)
{
	uint64_t first = safe_page(img), pg = first;
	if (!pg) return 0;
	for (int i = 0; i < img->nseg; i++) {
		for (uint64_t p = 0; p < img->seg[i].memsz / PAGE_SIZE; p++) {
			if (va(pg)[1] == PAIRS) {
				uint64_t nx = safe_page(img);
				if (!nx) return 0;
				va(pg)[0] = nx;
				pg = nx;
			}
			uint64_t n = va(pg)[1]++;
			va(pg)[2 + 2 * n] = img->seg[i].mem + p * PAGE_SIZE;
			va(pg)[3 + 2 * n] = img->seg[i].pages[p];
		}
	}
	return first;
}

int arch_kexec_prepare(const kexec_image_t *img)
{
	if (arch_get_cpu_ctx()->cpu_id != 0) return -EBUSY;
	plan_top = make_tables(img);
	plan_list = make_list(img);
	plan_stub = safe_page(img);
	if (!plan_top || !plan_list || !plan_stub) return -ENOMEM;
	memcpy(va(plan_stub), kexec_stub, (size_t)(kexec_stub_end - kexec_stub));
	return 0;
}

void arch_kexec_stop_cpus(void)
{
	if (arch_sleep_park_cpus(SLEEP_KEXEC))
		kprintf(KERN_WARN "kexec: a CPU did not answer, reset where it is\n");
	for (int i = 1; i < smp_ncpus; i++) arch_smp_reset_cpu(i);
}

/* No device writes to memory or interrupts any more: bus mastering and message
 * interrupts off in every function. Bridges only pass on; a display nobody
 * drives only reads its picture, and loses it without bus mastering. */
static void pci_quiet(void)
{
	int off = 0, still = 0;
	uint8_t b, d, f;
	uint32_t id, cls;
	for (int i = 0; i < pci_func_count(); i++) {
		if (pci_func_at(i, &b, &d, &f, &id, &cls) != 0) continue;
		uint8_t base = (uint8_t)(cls >> 16);
		if (base == 0x06 || (base == 0x03 && !pci_func_driver(i))) continue;
		pci_msgs_off(b, d, f);
		uint16_t cmd = pci_read16(b, d, f, 0x04);
		if (!(cmd & 4)) continue;
		pci_write16(b, d, f, 0x04, cmd & (uint16_t)~4u);
		off++;
		if (pci_read16(b, d, f, 0x04) & 4) still++;
	}
	kprintf(KERN_INFO "kexec: DMA off in %d PCI functions, still on in %d\n", off, still);
}

void arch_kexec_jump(const kexec_image_t *img)
{
	pci_quiet();
	outb(0x21, 0xff);
	outb(0xa1, 0xff);
	lapic_quiet();
	vmx_cpu_leave(0);
	uint64_t cr4 = 1u << 5;                          /* PAE, and LA57 as it is */
	if (arch_vm_la57()) cr4 |= 1u << 12;
	void (*go)(uint64_t, uint64_t, uint64_t, uint64_t) = (void (*)(uint64_t, uint64_t, uint64_t, uint64_t))plan_stub;
	__asm__ volatile("wbinvd; mov %0, %%cr3" :: "r"(plan_top) : "memory");
	go(plan_stub, plan_list, img->entry, cr4);
	for (;;) ;
}
