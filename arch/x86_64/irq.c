/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/export.h>
#include <kernel/irq.h>
#include <kernel/pci.h>
#include <kernel/sync.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/vm.h>
#include <asm/idt.h>
#include <asm/cpu.h>
#include <asm/mmu.h>

void irq_enable(void)  { __asm__ volatile("sti"); }
void irq_disable(void) { __asm__ volatile("cli"); }

/* Route one MSI vector to the calling CPU. MSI needs neither the IOAPIC nor the
 * MADT routing tables, and being edge-triggered it cannot storm like a shared
 * level line. Address and data from the Intel SDM. */
#define MSI_ADDR_BASE  0xFEE00000u

int pci_msi_enable(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t vector)
{
	return pci_msi_write(bus, dev, fn, MSI_ADDR_BASE | (lapic_self_id() << 12), vector);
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
EXPORT_STAY(pci_msi_attach);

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

/* A function whose messages are in use. ioremap cannot give a mapping back, so its
 * table is mapped once and stays. One driver owns a function and takes and gives back
 * its messages one after another; only the list is shared, and grows only. */
struct msix_func {
	struct msix_func  *next;
	volatile uint32_t *table;
	uint32_t           entries, used;   /* in the table; of those with a vector now */
	uint8_t            bus, dev, fn;
};
static struct msix_func *msix_funcs;
static spinlock_t msix_lock = SPINLOCK_INIT;

static struct msix_func *msix_known(uint8_t bus, uint8_t dev, uint8_t fn)
{
	uint64_t f = spin_lock_irq(&msix_lock);
	struct msix_func *m = msix_funcs;
	while (m && (m->bus != bus || m->dev != dev || m->fn != fn)) m = m->next;
	spin_unlock_irq(&msix_lock, f);
	return m;
}

int pci_msix_table(uint8_t bus, uint8_t dev, uint8_t fn, uint64_t *phys, uint32_t *bytes)
{
	uint8_t cap = pci_find_cap(bus, dev, fn, PCI_CAP_MSIX);
	if (!cap) return -1;
	uint32_t where = pci_read32(bus, dev, fn, cap + MSIX_TABLE), off = where & ~MSIX_TABLE_BAR, flags;
	uint64_t bar, size;
	*bytes = ((pci_read16(bus, dev, fn, cap + MSIX_CTRL) & MSIX_CTRL_LAST) + 1u) * MSIX_ENTRY_WORDS * (uint32_t)sizeof(uint32_t);
	if (pci_func_resource(pci_func_index(bus, dev, fn), (int)(where & MSIX_TABLE_BAR), &bar, &size, &flags)
	    || !(flags & PCI_RES_MEM) || size < *bytes || off > size - *bytes) return -1;
	*phys = bar + off;
	return 0;
}

static struct msix_func *msix_map(uint8_t bus, uint8_t dev, uint8_t fn)
{
	uint64_t at;
	uint32_t bytes;
	if (pci_msix_table(bus, dev, fn, &at, &bytes)) return NULL;
	struct msix_func *m = kmalloc(sizeof(*m));
	if (!m) return NULL;
	*m = (struct msix_func){ .entries = bytes / (MSIX_ENTRY_WORDS * (uint32_t)sizeof(uint32_t)), .bus = bus, .dev = dev, .fn = fn,
		.table = ioremap(at, bytes, VM_READ | VM_WRITE | VM_NOCACHE | VM_DEVICE) };
	if (!m->table) { kfree(m); return NULL; }
	uint64_t f = spin_lock_irq(&msix_lock);
	m->next = msix_funcs;
	msix_funcs = m;
	spin_unlock_irq(&msix_lock, f);
	return m;
}

int pci_msix_attach(uint8_t bus, uint8_t dev, uint8_t fn, uint32_t entry, irq_handler_t h, const char *name)
{
	uint8_t cap = pci_find_cap(bus, dev, fn, PCI_CAP_MSIX);
	if (!cap) return -1;
	struct msix_func *m = msix_known(bus, dev, fn);
	if (!m) m = msix_map(bus, dev, fn);
	if (!m || entry >= m->entries) return -1;
	volatile uint32_t *t = m->table + entry * MSIX_ENTRY_WORDS;
	if (m->used && !(t[3] & MSIX_ENTRY_MASKED)) return -1;   /* taken */
	int vec = msi_vector(h, name, "PCI-MSI-X");
	if (vec < 0) return -1;

	uint16_t ctrl = pci_read16(bus, dev, fn, cap + MSIX_CTRL) | MSIX_CTRL_EN;
	if (!m->used) {
		uint16_t cmd = pci_read16(bus, dev, fn, PCI_COMMAND);
		pci_write16(bus, dev, fn, PCI_COMMAND, cmd | PCI_CMD_MEM | PCI_CMD_MASTER | PCI_CMD_INTX_OFF);
		pci_write16(bus, dev, fn, cap + MSIX_CTRL, ctrl | MSIX_CTRL_MASKALL);
		/* all quiet, also what a kernel before this one left on (kexec) */
		for (uint32_t i = 0; i < m->entries; i++) m->table[i * MSIX_ENTRY_WORDS + 3] = MSIX_ENTRY_MASKED;
	}
	t[0] = MSI_ADDR_BASE | (lapic_self_id() << 12);
	t[1] = 0;
	t[2] = (uint32_t)vec;
	t[3] = 0;
	m->used++;
	pci_write16(bus, dev, fn, cap + MSIX_CTRL, ctrl & ~MSIX_CTRL_MASKALL);
	return vec;
}

void pci_msix_detach(uint8_t bus, uint8_t dev, uint8_t fn, int vec)
{
	struct msix_func *m = msix_known(bus, dev, fn);
	if (!m || vec < 0) return;
	for (uint32_t i = 0; i < m->entries; i++) {
		volatile uint32_t *t = m->table + i * MSIX_ENTRY_WORDS;
		if ((t[3] & MSIX_ENTRY_MASKED) || t[2] != (uint32_t)vec) continue;
		t[3] = MSIX_ENTRY_MASKED;
		(void)t[3];   /* comes back when the write has arrived: the device sends no more of these */
		if (--m->used == 0) {
			uint8_t cap = pci_find_cap(bus, dev, fn, PCI_CAP_MSIX);
			pci_write16(bus, dev, fn, cap + MSIX_CTRL, pci_read16(bus, dev, fn, cap + MSIX_CTRL) & ~MSIX_CTRL_EN);
			pci_write16(bus, dev, fn, PCI_COMMAND, pci_read16(bus, dev, fn, PCI_COMMAND) & ~PCI_CMD_INTX_OFF);
		}
		irq_register((uint32_t)vec, 0, NULL);
		return;
	}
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
