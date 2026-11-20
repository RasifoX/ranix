/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_IO_H
#define ASM_IO_H

#include <uapi/types.h>

/* x86-style port I/O as MIPS boards have it: the ISA/PCI I/O space is a
 * window in physical memory (Malta 0x18000000), reached uncached through
 * kseg1. The board sets the base before anything uses a port. */
extern uintptr_t mips_io_port_base;

static inline uint8_t  inb(uint16_t p)  { return *(volatile uint8_t  *)(mips_io_port_base + p); }
static inline uint16_t inw(uint16_t p)  { return *(volatile uint16_t *)(mips_io_port_base + p); }
static inline uint32_t inl(uint16_t p)  { return *(volatile uint32_t *)(mips_io_port_base + p); }
static inline void outb(uint16_t p, uint8_t v)  { *(volatile uint8_t  *)(mips_io_port_base + p) = v; }
static inline void outw(uint16_t p, uint16_t v) { *(volatile uint16_t *)(mips_io_port_base + p) = v; }
static inline void outl(uint16_t p, uint32_t v) { *(volatile uint32_t *)(mips_io_port_base + p) = v; }

#endif
