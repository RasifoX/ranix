/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* PC-style port I/O: a PCI host bridge forwards a window of memory as ports
 * (drivers/pci/ecam.c names it). A port outside it reads all ones, as one
 * without a device does on a PC. */
#ifndef ASM_IO_H
#define ASM_IO_H

#include <uapi/types.h>

struct arch_pio { volatile uint8_t *base; uint32_t first, end; };
extern struct arch_pio arch_pio;               /* cpu.c */

/* base + port: where port is, for first <= port < end */
static inline void arch_pio_window(volatile uint8_t *base, uint64_t first, uint64_t end)
{
	arch_pio = (struct arch_pio){ base, (uint32_t)first, (uint32_t)end };
}

static inline int arch_pio_has(uint16_t p) { return p >= arch_pio.first && p < arch_pio.end; }

/* What the caller stored in memory is seen before the device sees an out, and
 * what it reads from memory after an in is what the device had written by then.
 * One plain load or store each: a hypervisor can emulate no other. */
#define PIO_IN(name, type, insn) \
static inline type name(uint16_t p) \
{ \
	type v = (type)~0u; \
	if (arch_pio_has(p)) \
		__asm__ volatile(insn " %w0, %1\n\tdmb oshld" : "=r"(v) : "Q"(*(volatile type *)(arch_pio.base + p)) : "memory"); \
	return v; \
}
#define PIO_OUT(name, type, insn) \
static inline void name(uint16_t p, type v) \
{ \
	if (arch_pio_has(p)) \
		__asm__ volatile("dmb oshst\n\t" insn " %w1, %0" : "=Q"(*(volatile type *)(arch_pio.base + p)) : "r"(v) : "memory"); \
}
PIO_IN(inb, uint8_t, "ldrb")
PIO_IN(inw, uint16_t, "ldrh")
PIO_IN(inl, uint32_t, "ldr")
PIO_OUT(outb, uint8_t, "strb")
PIO_OUT(outw, uint16_t, "strh")
PIO_OUT(outl, uint32_t, "str")
#undef PIO_IN
#undef PIO_OUT

#endif
