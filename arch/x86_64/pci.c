/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* PCI configuration space through the PC's port pair 0xCF8/0xCFC
 * (configuration mechanism #1). */
#include <kernel/pci.h>
#include <asm/idt.h>
#include <asm/io.h>
#include <kernel/sync.h>

#define PCI_ADDR 0xCF8
#define PCI_DATA 0xCFC

/* The address and the access to its data are one step: held over both, interrupts
 * off, since a handler may read a register too. */
static spinlock_t ports = SPINLOCK_INIT;

static uint32_t pci_addr(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg)
{
	return 0x80000000u | ((uint32_t)bus << 16) | ((uint32_t)(dev & 0x1F) << 11)
	     | ((uint32_t)(fn & 0x07) << 8) | (reg & 0xFC);
}

uint32_t arch_pci_cfg_read32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg)
{
	uint64_t f = spin_lock_irq(&ports);
	outl(PCI_ADDR, pci_addr(bus, dev, fn, reg));
	uint32_t v = inl(PCI_DATA);
	spin_unlock_irq(&ports, f);
	return v;
}

void arch_pci_cfg_write32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg, uint32_t v)
{
	uint64_t f = spin_lock_irq(&ports);
	outl(PCI_ADDR, pci_addr(bus, dev, fn, reg));
	outl(PCI_DATA, v);
	spin_unlock_irq(&ports, f);
}

void arch_pci_cfg_write8(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg, uint8_t v)
{
	uint64_t f = spin_lock_irq(&ports);
	outl(PCI_ADDR, pci_addr(bus, dev, fn, reg));
	outb((uint16_t)(PCI_DATA + (reg & 3)), v);
	spin_unlock_irq(&ports, f);
}

/* The firmware wrote the 8259's line into the function; the line's vector */
#define PIC_LINES 16

int arch_pci_intx(uint8_t bus, uint8_t dev, uint8_t fn)
{
	uint8_t line = (uint8_t)pci_read16(bus, dev, fn, PCI_INT_LINE);
	return line < PIC_LINES ? VEC_PIC_FIRST + line : -1;
}

/* /proc/ioports on a PC, as Linux x86 lays it out (its PNP and legacy
 * claims): the first PCI window below the configuration ports with the
 * legacy devices in it, the ports themselves, and the window above them.
 * Xorg reads it to open the PCI windows to its I/O (hwEnableIO). */
void arch_ioports_each(void (*cb)(uint32_t, uint32_t, const char *, int, void *), void *ud)
{
	static const struct { uint16_t s, e; const char *n; } legacy[] = {
		{ 0x0000, 0x001f, "dma1" },   { 0x0020, 0x0021, "pic1" },     { 0x0040, 0x0043, "timer0" },
		{ 0x0050, 0x0053, "timer1" }, { 0x0060, 0x0060, "keyboard" }, { 0x0064, 0x0064, "keyboard" },
		{ 0x0070, 0x0077, "rtc0" },   { 0x0080, 0x008f, "dma page reg" }, { 0x00a0, 0x00a1, "pic2" },
		{ 0x00c0, 0x00df, "dma2" },   { 0x00f0, 0x00ff, "fpu" },      { 0x03c0, 0x03df, "vga+" },
		{ 0x03f8, 0x03ff, "serial" },
	};
	cb(0x0000, 0x0cf7, "PCI Bus 0000:00", 0, ud);
	for (unsigned i = 0; i < sizeof(legacy) / sizeof(legacy[0]); i++)
		cb(legacy[i].s, legacy[i].e, legacy[i].n, 1, ud);
	cb(0x0cf8, 0x0cff, "PCI conf1", 0, ud);
	cb(0x0d00, 0xffff, "PCI Bus 0000:00", 0, ud);
}
