/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <asm/idt.h>
#include <uapi/types.h>
#include <kernel/lib/string.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/mmu.h>

struct idt_entry {
	uint16_t offset_lo;
	uint16_t selector;
	uint8_t  ist;
	uint8_t  flags;
	uint16_t offset_mid;
	uint32_t offset_hi;
	uint32_t reserved;
} __attribute__((packed));

struct idtr {
	uint16_t limit;
	uint64_t base;
} __attribute__((packed));

static struct idt_entry idt[256];

void idt_set_gate(uint8_t vec, void *handler, uint8_t flags)
{
	uint64_t addr = (uint64_t)handler;
	idt[vec].offset_lo  = addr & 0xFFFF;
	idt[vec].selector   = 0x08;   /* kernel code segment */
	idt[vec].ist        = 0;
	idt[vec].flags      = flags;
	idt[vec].offset_mid = (addr >> 16) & 0xFFFF;
	idt[vec].offset_hi  = (addr >> 32) & 0xFFFFFFFF;
	idt[vec].reserved   = 0;
}

void idt_init(void)
{
	static void *exc_stubs[20] = {
		exc_stub_0,  exc_stub_1,  exc_stub_2,  exc_stub_3,
		exc_stub_4,  exc_stub_5,  exc_stub_6,  exc_stub_7,
		exc_stub_8,  exc_stub_9,  exc_stub_10, exc_stub_11,
		exc_stub_12, exc_stub_13, exc_stub_14, exc_stub_15,
		exc_stub_16, exc_stub_17, exc_stub_18, exc_stub_19,
	};

	for (int i = 0; i < 20; i++)
		idt_set_gate(i, exc_stubs[i], 0x8E);  /* present, ring0, interrupt gate */
	/* What a program may call by int n: these two (int3 is gdb's breakpoint,
	 * into 32-bit code's) and the system call below. Any other n is SIGSEGV. */
	idt_set_gate(3, exc_stub_3, 0xEE);
	idt_set_gate(4, exc_stub_4, 0xEE);
	idt[8].ist = 1;   /* #DF on its own stack (gdt.c): a kernel stack overflow is reported, not a triple fault */
	idt_set_gate(2, exc_stub_nmi, 0x8E);
	idt[2].ist = 2;   /* NMI on its own stack: it can land on the syscall entry's user stack */

	/* hardware IRQs from PIC */
	static void *irq_stubs[16] = {
		irq_stub_20, irq_stub_21, irq_stub_22, irq_stub_23,
		irq_stub_24, irq_stub_25, irq_stub_26, irq_stub_27,
		irq_stub_28, irq_stub_29, irq_stub_2a, irq_stub_2b,
		irq_stub_2c, irq_stub_2d, irq_stub_2e, irq_stub_2f,
	};

	for (int i = 0; i < 16; i++)
		idt_set_gate(0x20 + i, irq_stubs[i], 0x8E);

	for (int i = VEC_MSI_FIRST; i <= VEC_MSI_LAST; i++)
		idt_set_gate((uint8_t)i, irq_stubs_msi[i - VEC_MSI_FIRST], 0x8E);

	idt_set_gate(VEC_YIELD,   irq_stub_yield,   0x8E);
	idt_set_gate(VEC_SYSCALL, irq_stub_syscall, 0xEE);
	idt_set_gate(0xF0,        irq_stub_ipi,       0x8E);  /* SMP reschedule IPI */
	idt_set_gate(0xF1,        irq_stub_lapic,     0x8E);  /* per-CPU LAPIC timer */
	idt_set_gate(0xF2,        irq_stub_tlbshoot,  0x8E);  /* cross-CPU TLB shootdown */
	idt_set_gate(0xF3,        irq_stub_sleeppark, 0x8E);  /* park for a suspend (sleep.c) */

	struct idtr idtr = {
		.limit = sizeof(idt) - 1,
		.base  = (uint64_t)idt,
	};
	__asm__ volatile("lidt %0" :: "m"(idtr));
}

void idt_load(void)
{
	struct idtr idtr = {
		.limit = sizeof(idt) - 1,
		.base  = (uint64_t)idt,
	};
	__asm__ volatile("lidt %0" :: "m"(idtr));
}

/* Take every interrupt that waits now with take(), whatever its vector: what
 * another kernel (kexec) left pending has no gate here. IRQs are off, before
 * and after. */
void idt_take_all(void (*take)(void))
{
	uint64_t pg = (uint64_t)(uintptr_t)buddy_alloc(0);
	if (!pg) return;
	struct idt_entry *t = (struct idt_entry *)PHYS_TO_VIRT(pg), keep = idt[255];
	struct idtr now, tmp;
	idt_set_gate(255, take, 0x8E);
	memcpy(t, idt, sizeof idt);
	for (int i = 32; i < 255; i++) t[i] = t[255];
	idt[255] = keep;
	__asm__ volatile("sidt %0" : "=m"(now));
	tmp = now;
	tmp.base = (uint64_t)t;
	__asm__ volatile("lidt %0; sti; nop; nop; cli; lidt %1" :: "m"(tmp), "m"(now) : "memory");
	buddy_free(pg, 0);
}
