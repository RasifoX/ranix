/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* PCI configuration space through the PC's port pair 0xCF8/0xCFC
 * (configuration mechanism #1). */
#include <kernel/pci.h>
#include <asm/io.h>

#define PCI_ADDR 0xCF8
#define PCI_DATA 0xCFC

static uint32_t pci_addr(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg)
{
	return 0x80000000u | ((uint32_t)bus << 16) | ((uint32_t)(dev & 0x1F) << 11)
	     | ((uint32_t)(fn & 0x07) << 8) | (reg & 0xFC);
}

uint32_t arch_pci_cfg_read32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg)
{
	outl(PCI_ADDR, pci_addr(bus, dev, fn, reg));
	return inl(PCI_DATA);
}

void arch_pci_cfg_write32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg, uint32_t v)
{
	outl(PCI_ADDR, pci_addr(bus, dev, fn, reg));
	outl(PCI_DATA, v);
}

void arch_pci_cfg_write8(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg, uint8_t v)
{
	outl(PCI_ADDR, pci_addr(bus, dev, fn, reg));
	outb((uint16_t)(PCI_DATA + (reg & 3)), v);
}
