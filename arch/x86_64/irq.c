/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/irq.h>
#include <kernel/pci.h>
#include <kernel/sync.h>
#include <kernel/mm/vm.h>
#include <asm/idt.h>
#include <asm/cpu.h>
#include <asm/mmu.h>

void irq_enable(void)  { __asm__ volatile("sti"); }
void irq_disable(void) { __asm__ volatile("cli"); }

/* Route one MSI vector to the calling CPU. MSI needs neither the IOAPIC nor the
 * MADT routing tables, and being edge-triggered it cannot storm like a shared
 * level line. Layout from the PCI spec, address and data from the Intel SDM. */
#define MSI_CTRL       0x02
#define MSI_ADDR_LO    0x04
#define MSI_ADDR_HI    0x08
#define MSI_DATA_32    0x08
#define MSI_DATA_64    0x0C
#define MSI_CTRL_EN    0x0001
#define MSI_CTRL_MME   0x0070
#define MSI_CTRL_64BIT 0x0080
#define MSI_ADDR_BASE  0xFEE00000u

int pci_msi_enable(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t vector)
{
	uint8_t cap = pci_find_cap(bus, dev, fn, PCI_CAP_MSI);
	if (!cap) return -1;

	uint16_t ctrl = pci_read16(bus, dev, fn, cap + MSI_CTRL);
	pci_write32(bus, dev, fn, cap + MSI_ADDR_LO, MSI_ADDR_BASE | (lapic_self_id() << 12));
	if (ctrl & MSI_CTRL_64BIT) {
		pci_write32(bus, dev, fn, cap + MSI_ADDR_HI, 0);
		pci_write16(bus, dev, fn, cap + MSI_DATA_64, vector);
	} else {
		pci_write16(bus, dev, fn, cap + MSI_DATA_32, vector);
	}
	pci_write16(bus, dev, fn, cap + MSI_CTRL, (ctrl & ~MSI_CTRL_MME) | MSI_CTRL_EN);
	return 0;
}

/* The vectors above VEC_MSI_FIRST go to whichever device asks first: h on a free
 * one, -1 when none is left. It is registered before the device may send, so the
 * first message is not lost. */
static int msi_vector(irq_handler_t h, const char *name, const char *chip)
{
	static spinlock_t lock = SPINLOCK_INIT;
	int vec = -1;
	uint64_t f = spin_lock_irq(&lock);
	for (uint32_t v = VEC_MSI_FIRST + 1; v <= VEC_MSI_LAST && vec < 0; v++) {
		uint64_t owner = 0;
		irq_stat(v, 0, &owner);
		if (!owner) vec = (int)v;
	}
	if (vec >= 0) irq_register_chip((uint32_t)vec, h, name, chip);
	spin_unlock_irq(&lock, f);
	return vec;
}

int pci_msi_attach(uint8_t bus, uint8_t dev, uint8_t fn, irq_handler_t h, const char *name)
{
	int vec = msi_vector(h, name, "PCI-MSI");
	if (vec >= 0 && pci_msi_enable(bus, dev, fn, (uint8_t)vec) != 0) {
		irq_register((uint32_t)vec, 0, NULL);
		vec = -1;
	}
	return vec;
}

/* MSI-X (PCI 3.0, 6.8.2) keeps its messages in a table in one of the function's
 * memory BARs, four words an entry: address low and high, data, control. */
#define MSIX_CTRL         0x02
#define MSIX_TABLE        0x04     /* the BAR's number in the low 3 bits, the offset in the rest */
#define MSIX_TABLE_BAR    0x7u
#define MSIX_CTRL_EN      0x8000
#define MSIX_CTRL_MASKALL 0x4000
#define MSIX_CTRL_LAST    0x07FF   /* the last entry's number */
#define MSIX_ENTRY_WORDS  4
#define MSIX_ENTRY_MASKED 1u

int pci_msix_attach(uint8_t bus, uint8_t dev, uint8_t fn, uint32_t entry, irq_handler_t h, const char *name)
{
	uint8_t cap = pci_find_cap(bus, dev, fn, PCI_CAP_MSIX);
	if (!cap) return -1;
	uint16_t ctrl = pci_read16(bus, dev, fn, cap + MSIX_CTRL);
	uint32_t where = pci_read32(bus, dev, fn, cap + MSIX_TABLE), last = ctrl & MSIX_CTRL_LAST;
	uint32_t off = where & ~MSIX_TABLE_BAR, bytes = (last + 1) * MSIX_ENTRY_WORDS * (uint32_t)sizeof(uint32_t), flags;
	uint64_t bar, size;
	if (entry > last || pci_func_resource(pci_func_index(bus, dev, fn), (int)(where & MSIX_TABLE_BAR), &bar, &size, &flags)
	    || !(flags & PCI_RES_MEM) || size < bytes || off > size - bytes) return -1;
	volatile uint32_t *t = ioremap(bar + off, bytes, VM_READ | VM_WRITE | VM_NOCACHE | VM_DEVICE);
	int vec = t ? msi_vector(h, name, "PCI-MSI-X") : -1;
	if (vec < 0) return -1;

	uint16_t cmd = pci_read16(bus, dev, fn, PCI_COMMAND);
	pci_write16(bus, dev, fn, PCI_COMMAND, cmd | PCI_CMD_MEM | PCI_CMD_MASTER | PCI_CMD_INTX_OFF);
	pci_write16(bus, dev, fn, cap + MSIX_CTRL, ctrl | MSIX_CTRL_EN | MSIX_CTRL_MASKALL);
	if (!(ctrl & MSIX_CTRL_EN))   /* the first entry taken: the others stay quiet */
		for (uint32_t i = 0; i <= last; i++) t[i * MSIX_ENTRY_WORDS + 3] = MSIX_ENTRY_MASKED;
	t += entry * MSIX_ENTRY_WORDS;
	t[0] = MSI_ADDR_BASE | (lapic_self_id() << 12);
	t[1] = 0;
	t[2] = (uint32_t)vec;
	t[3] = 0;
	pci_write16(bus, dev, fn, cap + MSIX_CTRL, (ctrl | MSIX_CTRL_EN) & ~MSIX_CTRL_MASKALL);
	return vec;
}

void pci_msix_detach(uint8_t bus, uint8_t dev, uint8_t fn, int vec)
{
	uint8_t cap = pci_find_cap(bus, dev, fn, PCI_CAP_MSIX);
	if (!cap || vec < 0) return;
	pci_write16(bus, dev, fn, cap + MSIX_CTRL, pci_read16(bus, dev, fn, cap + MSIX_CTRL) & ~MSIX_CTRL_EN);
	pci_write16(bus, dev, fn, PCI_COMMAND, pci_read16(bus, dev, fn, PCI_COMMAND) & ~PCI_CMD_INTX_OFF);
	irq_register((uint32_t)vec, 0, NULL);
}

uint64_t irq_save(void)
{
	return arch_irq_save();
}

int irq_enabled(void)
{
	uint64_t flags;
	__asm__ volatile("pushfq; pop %0" : "=r"(flags));
	return (flags & 0x200) != 0;   /* IF */
}

void irq_restore(uint64_t flags)
{
	arch_irq_restore(flags);
}
