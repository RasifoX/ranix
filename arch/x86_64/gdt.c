/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <asm/gdt.h>
#include <kernel/lib/string.h>
#include <kernel/percpu.h>
#include <kernel/smp.h>
#include <uapi/types.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/pages.h>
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
} __attribute__((packed));

/* The same with the I/O permission bitmap (a set bit denies the port) and the
 * byte of ones the CPU reads past its end. In use only while iopb points at
 * it: a task with no ioperm/iopl access has iopb past the limit, so every port
 * faults whatever the bitmap holds. 8 KB a CPU that almost no machine needs:
 * made when the first task asks for a port (tss_io_prepare). */
struct tss64_io {
	struct tss64 t;
	uint8_t      io_bitmap[TSS_IO_BITMAP_BYTES + 1];
} __attribute__((packed));

#define TSS_IOPB_VALID   ((uint16_t)__builtin_offsetof(struct tss64_io, io_bitmap))
#define TSS_IOPB_INVALID ((uint16_t)0xffff)

_Static_assert(sizeof(struct tss64) - 1 == 0x67, "a VM exit leaves TR this limit (gdt_reload)");

/* One table per CPU, laid out as gdt.h numbers the selectors. The user's
 * segments are flat, 32-bit code and data with the whole 4 GB, and marked
 * accessed already, so loading one does not write here. */
struct cpu_gdt { uint64_t d[GDT_ENTRIES]; } __attribute__((aligned(64)));
static DEFINE_PER_CPU(struct cpu_gdt, cpu_gdt);
static DEFINE_PER_CPU(struct gdtr, cpu_gdtr);

static const uint64_t gdt_flat[GDT_ENTRIES] = {
	[GDT_KCODE >> 3]      = 0x00209A0000000000ULL,
	[GDT_KDATA >> 3]      = 0x0000920000000000ULL,
	[GDT_USER32_CS >> 3]  = 0x00CFFB000000FFFFULL,
	[GDT_USER_DS >> 3]    = 0x00CFF3000000FFFFULL,
	[GDT_USER_CS >> 3]    = 0x00AFFB000000FFFFULL,
};

static DEFINE_PER_CPU(struct tss64, cpu_tss);
static DEFINE_PER_CPU(struct tss64_io *, cpu_tss_io);
/* the one of the two the task register points at */
static DEFINE_PER_CPU(struct tss64 *, cpu_tss_live);
/* it is the one with the bitmap, but TR's limit ends before that (gdt_reload) */
static DEFINE_PER_CPU(uint8_t, tr_short);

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

/* at every switch: the stack an interrupt from user mode starts on */
void tss_set_rsp0(uint64_t rsp0)
{
	(*this_cpu_ptr(&cpu_tss_live))->rsp0 = rsp0;
}

/* The TSS descriptor of a table: t, its limit covering bytes. */
static void gdt_set_tss(struct cpu_gdt *g, const struct tss64 *t, uint32_t bytes)
{
	uint64_t base = (uint64_t)t, lim = bytes - 1;
	g->d[GDT_TSS >> 3] = (lim & 0xFFFF) | (base & 0xFFFFFF) << 16 | 0x89ULL << 40 |
	                     (lim >> 16 & 0xF) << 48 | (base >> 24 & 0xFF) << 56;
	g->d[(GDT_TSS >> 3) + 1] = base >> 32;
}

/* TR from the table, with the limit written there. LTR takes a TSS that is
 * not busy and marks it so. */
static void tr_load(struct cpu_gdt *g)
{
	g->d[GDT_TSS >> 3] &= ~(2ULL << 40);
	__asm__ volatile("ltr %w0" :: "r"(GDT_TSS) : "memory");
}

/* Every CPU's TSS with a bitmap, before the first task gets a port: a switch,
 * which loads it, cannot allocate. 0, or -1 without memory. */
int tss_io_prepare(void)
{
	for (int c = 0; c < smp_ncpus; c++) {
		if (__atomic_load_n(per_cpu_ptr(&cpu_tss_io, c), __ATOMIC_ACQUIRE)) continue;
		struct tss64_io *n = pages_zalloc(sizeof(*n)), *had = NULL;
		if (!n) return -1;
		memset(n->io_bitmap, 0xff, sizeof(n->io_bitmap));
		if (!__atomic_compare_exchange_n(per_cpu_ptr(&cpu_tss_io, c), &had, n, 0,
		                                 __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
			pages_free(n, sizeof(*n));   /* another task was as quick */
	}
	return 0;
}

/* This CPU onto the TSS that has a bitmap, with what the plain one holds; it
 * keeps using the old one until TR has the new. */
static void tss_go_io(struct tss64_io *io)
{
	struct tss64 **live = this_cpu_ptr(&cpu_tss_live);
	struct cpu_gdt *g = this_cpu_ptr(&cpu_gdt);
	uint8_t *cut = this_cpu_ptr(&tr_short);
	if (*live != &io->t) {
		io->t = **live;
		gdt_set_tss(g, &io->t, sizeof(*io));
	} else if (!*cut) return;
	tr_load(g);
	*live = &io->t;
	*cut = 0;
}

/* This CPU's bitmap: the first bytes from bits (the rest of what was there
 * before, up to was, back to ones), and iopb pointed at it; bits NULL with
 * bytes 0 shuts every port. Interrupts off: a switch on this CPU in between
 * would load another task's. */
void tss_io_bitmap_load(const uint8_t *bits, uint32_t bytes, uint32_t was)
{
	struct tss64_io *io = *this_cpu_ptr(&cpu_tss_io);
	if (!bits || !io) { (*this_cpu_ptr(&cpu_tss_live))->iopb = TSS_IOPB_INVALID; return; }
	tss_go_io(io);
	if (bytes > TSS_IO_BITMAP_BYTES) bytes = TSS_IO_BITMAP_BYTES;
	memcpy(io->io_bitmap, bits, bytes);
	if (was > bytes) memset(io->io_bitmap + bytes, 0xff, was - bytes);
	io->t.iopb = TSS_IOPB_VALID;
}

void gdt_init(int cpu_id)
{
	struct cpu_gdt *g = per_cpu_ptr(&cpu_gdt, cpu_id);
	struct tss64 **live = per_cpu_ptr(&cpu_tss_live, cpu_id);
	if (!*live) *live = per_cpu_ptr(&cpu_tss, cpu_id);   /* once: gdt_init runs again on resume */
	struct tss64 *t = *live;
	int io = t != per_cpu_ptr(&cpu_tss, cpu_id);

	memcpy(g->d, gdt_flat, sizeof(gdt_flat));
	gdt_set_tss(g, t, io ? sizeof(struct tss64_io) : sizeof(struct tss64));

	t->iopb = TSS_IOPB_INVALID;   /* the next switch loads a task's ports */
	if (!t->ist[0]) t->ist[0] = df_stack_top(cpu_id);
	if (!t->ist[1]) t->ist[1] = nmi_stack_top(cpu_id);

	struct gdtr *r = per_cpu_ptr(&cpu_gdtr, cpu_id);
	r->limit = sizeof(*g) - 1;
	r->base  = (uint64_t)g;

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
		:: "m"(*r), "r"(0), "r"(GDT_KDATA), "i"(GDT_KCODE) : "rax", "memory"
	);
	tr_load(g);
	per_cpu(tr_short, cpu_id) = 0;
}

/* After a VM exit, which loads GDTR and TR with limits of its own (SDM
 * 27.5.2: 0xffff and 0x67). The table's comes back at once. TR's is the plain
 * TSS's; it cuts off an I/O bitmap, and LTR is slow, so that waits for a task
 * that has ports. */
void gdt_reload(void)
{
	struct tss64 *t = *this_cpu_ptr(&cpu_tss_live);
	__asm__ volatile("lgdt %0" :: "m"(*this_cpu_ptr(&cpu_gdtr)));
	if (t == this_cpu_ptr(&cpu_tss)) return;
	if (t->iopb == TSS_IOPB_VALID) tr_load(this_cpu_ptr(&cpu_gdt));
	else *this_cpu_ptr(&tr_short) = 1;
}

/* A segment register keeps what it was loaded with, so the caller loads the
 * registers that name one of these after this. */
void gdt_tls_load(const uint64_t d[GDT_TLS_ENTRIES])
{
	uint64_t *t = &this_cpu_ptr(&cpu_gdt)->d[GDT_TLS_MIN];
	for (int i = 0; i < GDT_TLS_ENTRIES; i++)
		if (t[i] != d[i]) t[i] = d[i];
}
