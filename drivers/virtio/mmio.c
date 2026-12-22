/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Virtio over a window of registers in memory (virtio 1.2, 4.2): the bus of
 * machines without PCI, where the board's description lists the windows and an
 * empty one answers with device type 0. Version 1 is the interface of before
 * 1.0 (4.2.4), still what QEMU's virt machines give unless told otherwise;
 * version 2 is the standard's. */
#include <drivers/irqchip/irqchip.h>
#include <drivers/virtio/virtio.h>
#include <kernel/fdt.h>
#include <kernel/hal.h>
#include <kernel/irq.h>
#include <kernel/kprintf.h>
#include <kernel/mm/vm.h>
#include <kernel/mm/pmm.h>
#include <asm/mmu.h>

enum {
	R_MAGIC = 0x000, R_VERSION = 0x004, R_DEVICE_ID = 0x008,
	R_DEV_FEATURES = 0x010, R_DEV_FEATURES_SEL = 0x014,
	R_DRV_FEATURES = 0x020, R_DRV_FEATURES_SEL = 0x024,
	R_GUEST_PAGE_SIZE = 0x028,                     /* version 1 */
	R_QUEUE_SEL = 0x030, R_QUEUE_MAX = 0x034, R_QUEUE_NUM = 0x038,
	R_QUEUE_ALIGN = 0x03C, R_QUEUE_PFN = 0x040,    /* version 1 */
	R_QUEUE_READY = 0x044, R_QUEUE_NOTIFY = 0x050,
	R_IRQ_STATUS = 0x060, R_IRQ_ACK = 0x064, R_STATUS = 0x070,
	R_QUEUE_DESC = 0x080, R_QUEUE_DRIVER = 0x090, R_QUEUE_DEVICE = 0x0A0,
	R_CONFIG_GEN = 0x0FC, R_CONFIG = 0x100,
};
#define MAGIC 0x74726976u                              /* "virt" */

static uint32_t rd(virtio_dev_t *d, unsigned r) { return reg_read32((uintptr_t)d->regs + r); }

/* everything written to memory before is there for the device to see */
static void wr(virtio_dev_t *d, unsigned r, uint32_t v)
{
	smp_mb();
	reg_write32((uintptr_t)d->regs + r, v);
}

static uint8_t mmio_status(virtio_dev_t *d) { return (uint8_t)rd(d, R_STATUS); }

static void mmio_set_status(virtio_dev_t *d, uint8_t s)
{
	wr(d, R_STATUS, s);
	if (!s && d->version == 1) wr(d, R_GUEST_PAGE_SIZE, PAGE_SIZE);
}

static uint64_t mmio_features(virtio_dev_t *d)
{
	wr(d, R_DEV_FEATURES_SEL, 0);
	uint64_t f = rd(d, R_DEV_FEATURES);
	wr(d, R_DEV_FEATURES_SEL, 1);
	if (d->version > 1) f |= (uint64_t)rd(d, R_DEV_FEATURES) << 32;
	return f;
}

static void mmio_set_features(virtio_dev_t *d, uint64_t f)
{
	wr(d, R_DRV_FEATURES_SEL, 0);
	wr(d, R_DRV_FEATURES, (uint32_t)f);
	if (d->version == 1) return;
	wr(d, R_DRV_FEATURES_SEL, 1);
	wr(d, R_DRV_FEATURES, (uint32_t)(f >> 32));
}

static uint32_t mmio_queue_max(virtio_dev_t *d, unsigned index)
{
	wr(d, R_QUEUE_SEL, index);
	return rd(d, R_QUEUE_MAX);
}

static void wr64(virtio_dev_t *d, unsigned r, uint64_t v)
{
	wr(d, r, (uint32_t)v);
	wr(d, r + 4, (uint32_t)(v >> 32));
}

static int mmio_queue_set(virtio_dev_t *d, unsigned index, uint32_t size, uint64_t desc, uint64_t avail, uint64_t used)
{
	wr(d, R_QUEUE_SEL, index);
	wr(d, R_QUEUE_NUM, size);
	if (d->version == 1) {
		if (desc / PAGE_SIZE > 0xFFFFFFFFu) return -1;
		wr(d, R_QUEUE_ALIGN, PAGE_SIZE);
		wr(d, R_QUEUE_PFN, (uint32_t)(desc / PAGE_SIZE));
		return 0;
	}
	wr64(d, R_QUEUE_DESC, desc);
	wr64(d, R_QUEUE_DRIVER, avail);
	wr64(d, R_QUEUE_DEVICE, used);
	wr(d, R_QUEUE_READY, 1);
	return 0;
}

static void mmio_notify(virtio_dev_t *d, unsigned index) { wr(d, R_QUEUE_NOTIFY, index); }

static uint32_t mmio_isr(virtio_dev_t *d)
{
	uint32_t why = rd(d, R_IRQ_STATUS);
	if (why) wr(d, R_IRQ_ACK, why);
	return why;
}

/* read again when the device changed it meanwhile */
static void mmio_config(virtio_dev_t *d, unsigned off, void *buf, unsigned len)
{
	uint8_t *b = buf;
	uint32_t gen;
	do {
		gen = d->version > 1 ? rd(d, R_CONFIG_GEN) : 0;
		smp_mb();
		if (len == 8) for (int i = 0; i < 2; i++) ((uint32_t *)buf)[i] = rd(d, R_CONFIG + off + 4 * (unsigned)i);
		else if (len == 4) *(uint32_t *)buf = rd(d, R_CONFIG + off);
		else if (len == 2) *(uint16_t *)buf = reg_read16((uintptr_t)d->regs + R_CONFIG + off);
		else for (unsigned i = 0; i < len; i++) b[i] = reg_read8((uintptr_t)d->regs + R_CONFIG + off + i);
		smp_mb();
	} while (d->version > 1 && gen != rd(d, R_CONFIG_GEN));
}

static const virtio_ops_t mmio_ops = {
	.status = mmio_status, .set_status = mmio_set_status,
	.features = mmio_features, .set_features = mmio_set_features,
	.queue_max = mmio_queue_max, .queue_set = mmio_queue_set,
	.notify = mmio_notify, .isr = mmio_isr, .config = mmio_config,
};

int virtio_mmio_probe(uint64_t pa, uint64_t size, uint32_t irq)
{
	virtio_dev_t d = { .ops = &mmio_ops, .irq = irq };
	if (size < R_CONFIG) return -1;
	d.regs = ioremap(pa, size, VM_READ | VM_WRITE | VM_NOCACHE | VM_DEVICE);
	if (!d.regs || rd(&d, R_MAGIC) != MAGIC) return -1;
	d.version = rd(&d, R_VERSION);
	d.type    = rd(&d, R_DEVICE_ID);
	if (!d.type) return -1;                        /* an empty window */
	if (d.version != 1 && d.version != 2) {
		kprintf(KERN_WARN "virtio: device at 0x%llx has interface version %u, not known here\n", pa, d.version);
		return -1;
	}
	return virtio_probe(&d);
}

/* Every window the device tree lists, in its order. QEMU's virt machines fill
 * them so that the first disk in the tree is the one Linux calls vda, too. */
void virtio_mmio_register(void)
{
	uint64_t pa, size;
	uint32_t len;
	for (int n = -1; (n = fdt_find_compatible(n, "virtio,mmio")) >= 0; ) {
		const void *spec = fdt_prop(n, "interrupts", &len);
		int irq = spec ? irqchip_dt_irq(spec, len / 4) : -1;
		if (fdt_reg(n, 0, &pa, &size) == 0) virtio_mmio_probe(pa, size, irq > 0 ? (uint32_t)irq : 0);
	}
}
