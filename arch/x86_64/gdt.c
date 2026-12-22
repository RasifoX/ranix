/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <asm/gdt.h>
#include <kernel/lib/string.h>
#include <kernel/smp.h>
#include <uapi/types.h>
#include <kernel/mm/buddy.h>
#include <asm/mmu.h>

struct gdtr {
	uint16_t limit;
	uint64_t base;
} __attribute__((packed));

struct tss64 {
	uint32_t reserved0;
	uint64_t rsp0;
	uint64_t rsp1;
	uint64_t rsp2;
	uint64_t reserved1;
	uint64_t ist[7];
	uint64_t reserved2;
	uint16_t reserved3;
	uint16_t iopb;
	/* The I/O permission bitmap (a set bit denies the port) and the byte of
	 * ones the CPU reads past its end. In use only while iopb points at it:
	 * a task with no ioperm/iopl access has iopb past the limit, so every
	 * port faults whatever the bitmap holds. */
	uint8_t  io_bitmap[TSS_IO_BITMAP_BYTES + 1];
} __attribute__((packed));

#define TSS_IOPB_VALID   ((uint16_t)__builtin_offsetof(struct tss64, io_bitmap))
#define TSS_IOPB_INVALID ((uint16_t)0xffff)

/* One table per CPU, laid out as gdt.h numbers the selectors. The user's
 * segments are flat, 32-bit code and data with the whole 4 GB, and marked
 * accessed already, so loading one does not write here. */
static struct { uint64_t d[GDT_ENTRIES]; } __attribute__((aligned(64))) cpu_gdt[MAX_CPUS];

static const uint64_t gdt_flat[GDT_ENTRIES] = {
	[GDT_KCODE >> 3]      = 0x00209A0000000000ULL,
	[GDT_KDATA >> 3]      = 0x0000920000000000ULL,
	[GDT_USER32_CS >> 3]  = 0x00CFFB000000FFFFULL,
	[GDT_USER_DS >> 3]    = 0x00CFF3000000FFFFULL,
	[GDT_USER_CS >> 3]    = 0x00AFFB000000FFFFULL,
};

static struct tss64 cpu_tss[MAX_CPUS];

/* The double fault's own stack (TSS IST1, idt.c gives #DF ist 1). A #DF on a
 * kernel stack that overflowed pushed its frame onto the same broken stack,
 * faulted again and triple-faulted: the machine reset with nothing in pstore
 * (Casper, 11-26 01:05). The boot CPU's is here; an AP takes two pages when
 * it comes up (the allocator is running by then), or shares the boot CPU's
 * if there are none, which only matters if two CPUs double-fault at once. */
#define DF_STACK_SIZE 8192
static uint8_t df_stack_boot[DF_STACK_SIZE] __attribute__((aligned(16)));

static uint64_t df_stack_top(int cpu_id)
{
	if (cpu_id == 0) return (uint64_t)&df_stack_boot[DF_STACK_SIZE];
	uint64_t pa = (uint64_t)buddy_alloc(1);   /* 2 pages */
	if (!pa) return (uint64_t)&df_stack_boot[DF_STACK_SIZE];
	return (uint64_t)PHYS_TO_VIRT(pa) + DF_STACK_SIZE;
}
/* The NMI's own stack (TSS IST2, idt.c gives NMI ist 2): an NMI can arrive in
 * the syscall entry before the switch to the kernel stack. Two pages per CPU,
 * as the double fault's. */
static uint8_t nmi_stack_boot[DF_STACK_SIZE] __attribute__((aligned(16)));

static uint64_t nmi_stack_top(int cpu_id)
{
	if (cpu_id == 0) return (uint64_t)&nmi_stack_boot[DF_STACK_SIZE];
	uint64_t pa = (uint64_t)buddy_alloc(1);
	if (!pa) return (uint64_t)&nmi_stack_boot[DF_STACK_SIZE];
	return (uint64_t)PHYS_TO_VIRT(pa) + DF_STACK_SIZE;
}
static struct gdtr  cpu_gdtr[MAX_CPUS];
static uint8_t      tr_short[MAX_CPUS];   /* TR's limit ends before the I/O bitmap (gdt_reload) */
static void tr_load(int c);

void tss_set_rsp0(uint64_t rsp0)
{
	uint64_t gs_base;
	__asm__ volatile("movq %%gs:0, %0" : "=r"(gs_base));
	/* gs:0 is cpu_context_t->self; cpu_id is at offset 32 */
	uint64_t cpu_id;
	__asm__ volatile("movq %%gs:32, %0" : "=r"(cpu_id));
	if (cpu_id < MAX_CPUS)
		cpu_tss[cpu_id].rsp0 = rsp0;
}

static int tss_cpu(void)
{
	uint64_t cpu_id;
	__asm__ volatile("movq %%gs:32, %0" : "=r"(cpu_id));
	return cpu_id < MAX_CPUS ? (int)cpu_id : -1;
}

/* This CPU's bitmap: the first bytes from bits (the rest of what was there
 * before, up to was, back to ones), and iopb pointed at it; bits NULL with
 * bytes 0 shuts every port. Interrupts off: a switch on this CPU in between
 * would load another task's. */
void tss_io_bitmap_load(const uint8_t *bits, uint32_t bytes, uint32_t was)
{
	int c = tss_cpu();
	if (c < 0) return;
	struct tss64 *t = &cpu_tss[c];
	if (!bits) { t->iopb = TSS_IOPB_INVALID; return; }
	if (bytes > TSS_IO_BITMAP_BYTES) bytes = TSS_IO_BITMAP_BYTES;
	memcpy(t->io_bitmap, bits, bytes);
	if (was > bytes) memset(t->io_bitmap + bytes, 0xff, was - bytes);
	t->iopb = TSS_IOPB_VALID;
	if (tr_short[c]) { tr_load(c); tr_short[c] = 0; }
}

/* TR from the table, with the limit written there. LTR takes a TSS that is
 * not busy and marks it so. */
static void tr_load(int c)
{
	cpu_gdt[c].d[GDT_TSS >> 3] &= ~(2ULL << 40);
	__asm__ volatile("ltr %w0" :: "r"(GDT_TSS));
}

void gdt_init(int cpu_id)
{
	if ((unsigned)cpu_id >= MAX_CPUS) cpu_id = 0;

	uint64_t *d = cpu_gdt[cpu_id].d;
	memcpy(d, gdt_flat, sizeof(gdt_flat));
	uint64_t base = (uint64_t)&cpu_tss[cpu_id], lim = sizeof(struct tss64) - 1;
	d[GDT_TSS >> 3] = (lim & 0xFFFF) | (base & 0xFFFFFF) << 16 | 0x89ULL << 40 |
	                  (lim >> 16 & 0xF) << 48 | (base >> 24 & 0xFF) << 56;
	d[(GDT_TSS >> 3) + 1] = base >> 32;

	cpu_tss[cpu_id].iopb = TSS_IOPB_INVALID;
	memset(cpu_tss[cpu_id].io_bitmap, 0xff, sizeof(cpu_tss[cpu_id].io_bitmap));
	if (!cpu_tss[cpu_id].ist[0])   /* once: gdt_init runs again on resume */
		cpu_tss[cpu_id].ist[0] = df_stack_top(cpu_id);
	if (!cpu_tss[cpu_id].ist[1])
		cpu_tss[cpu_id].ist[1] = nmi_stack_top(cpu_id);

	cpu_gdtr[cpu_id].limit = sizeof(cpu_gdt[0]) - 1;
	cpu_gdtr[cpu_id].base  = (uint64_t)d;

	/* ds and es null: the kernel uses neither. No LDT: a selector that asks
	 * for one names nothing (ldt.c). */
	__asm__ volatile(
		"lgdt %0\n"
		"lldt %w1\n"
		"mov %w1, %%ds\n"
		"mov %w1, %%es\n"
		"mov %w2, %%ss\n"
		"pushq %3\n"
		"lea 1f(%%rip), %%rax\n"
		"pushq %%rax\n"
		"lretq\n"
		"1:\n"
		:: "m"(cpu_gdtr[cpu_id]), "r"(0), "r"(GDT_KDATA), "i"(GDT_KCODE) : "rax", "memory"
	);
	tr_load(cpu_id);
	tr_short[cpu_id] = 0;
}

/* After a VM exit, which loads GDTR and TR with limits of its own (SDM
 * 27.5.2: 0xffff and 0x67). The table's comes back at once. TR's cuts the I/O
 * bitmap off and LTR is slow, so that waits for a task that has ports. */
void gdt_reload(void)
{
	int c = tss_cpu();
	if (c < 0) return;
	__asm__ volatile("lgdt %0" :: "m"(cpu_gdtr[c]));
	if (cpu_tss[c].iopb == TSS_IOPB_VALID) tr_load(c);
	else tr_short[c] = 1;
}
