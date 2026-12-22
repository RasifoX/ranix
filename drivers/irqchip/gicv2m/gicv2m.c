/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* MSI for a GICv2: a register frame that turns a device's memory write into a
 * shared interrupt (GICv2m, Arm Server Base System Architecture, appendix E). */
#include <drivers/irqchip/gicv2m.h>
#include <drivers/irqchip/irqchip.h>
#include <kernel/fdt.h>
#include <kernel/hal.h>
#include <kernel/irq.h>
#include <kernel/kprintf.h>
#include <kernel/mm/vm.h>
#include <kernel/pci.h>
#include <kernel/sync.h>

#define V2M_BYTES    0x1000
#define V2M_TYPER    0x008     /* the frame's first interrupt in bits 16-25, how many in 0-9 */
#define V2M_SETSPI   0x040     /* write an interrupt's number: it happens */

static uint64_t frame;             /* physical; 0: no frame */
static uint32_t first, count;

void gicv2m_init(void)
{
	uint64_t pa;
	int node = fdt_find_compatible(-1, "arm,gic-v2m-frame");
	if (node < 0 || fdt_reg(node, 0, &pa, NULL) != 0) return;
	volatile uint8_t *va = ioremap(pa, V2M_BYTES, VM_READ | VM_WRITE | VM_NOCACHE | VM_DEVICE);
	if (!va) return;
	uint32_t t = reg_read32((uintptr_t)(va + V2M_TYPER));
	/* the tree may know better than the register */
	first = fdt_u32(node, "arm,msi-base-spi", t >> 16 & 0x3FF);
	count = fdt_u32(node, "arm,msi-num-spis", t & 0x3FF);
	frame = pa;
	if (first + count > irq_slots()) count = first < irq_slots() ? irq_slots() - first : 0;
	kprintf(KERN_INFO "irq: gic v2m, msi %u to %u\n", first, first + count - 1);
}

/* An interrupt of the frame's that nobody has. The handler is there before the
 * device may send, so its first message is not lost. */
int pci_msi_attach(uint8_t bus, uint8_t dev, uint8_t fn, irq_handler_t h, const char *name)
{
	static spinlock_t lock = SPINLOCK_INIT;
	int irq = -1;
	if (!frame) return -1;
	uint64_t f = spin_lock_irq(&lock);
	for (uint32_t i = first; i < first + count && irq < 0; i++)
		if (!irq_name(i, 0, NULL)) irq = (int)i;
	if (irq >= 0) irq_register_chip((uint32_t)irq, h, name, "PCI-MSI");
	spin_unlock_irq(&lock, f);
	if (irq < 0) return -1;
	irqchip_set_edge((uint32_t)irq, 1);
	irqchip_enable_irq((uint32_t)irq);
	if (pci_msi_write(bus, dev, fn, frame + V2M_SETSPI, (uint16_t)irq) != 0) {
		irqchip_mask_unhandled((uint32_t)irq);
		irq_register((uint32_t)irq, NULL, NULL);
		return -1;
	}
	return irq;
}
