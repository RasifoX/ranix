/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Virtio over PCI (virtio 1.2, 4.1): vendor capabilities say in which BAR and
 * where each block of registers is. Interrupts come over the function's pin.
 * A device that only has the ports of before 1.0 is left alone. */
#include <drivers/virtio/virtio.h>
#include <kernel/hal.h>
#include <kernel/kprintf.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/vm.h>
#include <kernel/pci.h>

#define VENDOR_VIRTIO   0x1AF4
#define ID_FIRST        0x1000u     /* transitional: the type is the subsystem id */
#define ID_MODERN       0x1040u     /* plus the type */
#define PCI_SUBSYSTEM   0x2C

enum { CAP_COMMON = 1, CAP_NOTIFY, CAP_ISR, CAP_DEVICE };

/* the common configuration, offsets (4.1.4.3) */
enum {
	C_DEV_FEATURES_SEL = 0x00, C_DEV_FEATURES = 0x04, C_DRV_FEATURES_SEL = 0x08, C_DRV_FEATURES = 0x0C,
	C_MSIX = 0x10, C_STATUS = 0x14, C_GENERATION = 0x15,
	C_QUEUE_SEL = 0x16, C_QUEUE_SIZE = 0x18, C_QUEUE_MSIX = 0x1A, C_QUEUE_ENABLE = 0x1C, C_QUEUE_NOTIFY = 0x1E,
	C_QUEUE_DESC = 0x20, C_QUEUE_DRIVER = 0x28, C_QUEUE_DEVICE = 0x30, C_BYTES = 0x38,
};
#define NO_VECTOR 0xFFFF
#define QUEUES    16                /* doorbells kept */

typedef struct {
	volatile uint8_t *isr, *notify, *device;
	uint32_t notify_len, notify_mul, device_len;
	volatile uint8_t *bell[QUEUES];
} vpci_t;

static uint8_t  rd8(virtio_dev_t *d, unsigned r)  { return reg_read8((uintptr_t)d->regs + r); }
static uint16_t rd16(virtio_dev_t *d, unsigned r) { return reg_read16((uintptr_t)d->regs + r); }
static uint32_t rd32(virtio_dev_t *d, unsigned r) { return reg_read32((uintptr_t)d->regs + r); }
/* everything written to memory before is there for the device to see */
static void wr8(virtio_dev_t *d, unsigned r, uint8_t v)   { smp_mb(); reg_write8((uintptr_t)d->regs + r, v); }
static void wr16(virtio_dev_t *d, unsigned r, uint16_t v) { smp_mb(); reg_write16((uintptr_t)d->regs + r, v); }
static void wr32(virtio_dev_t *d, unsigned r, uint32_t v) { smp_mb(); reg_write32((uintptr_t)d->regs + r, v); }

static void wr64(virtio_dev_t *d, unsigned r, uint64_t v)
{
	wr32(d, r, (uint32_t)v);
	wr32(d, r + 4, (uint32_t)(v >> 32));
}

static uint8_t vpci_status(virtio_dev_t *d) { return rd8(d, C_STATUS); }

static void vpci_set_status(virtio_dev_t *d, uint8_t s)
{
	wr8(d, C_STATUS, s);
	if (!s) wr16(d, C_MSIX, NO_VECTOR);
}

static uint64_t vpci_features(virtio_dev_t *d)
{
	wr32(d, C_DEV_FEATURES_SEL, 0);
	uint64_t f = rd32(d, C_DEV_FEATURES);
	wr32(d, C_DEV_FEATURES_SEL, 1);
	return f | (uint64_t)rd32(d, C_DEV_FEATURES) << 32;
}

static void vpci_set_features(virtio_dev_t *d, uint64_t f)
{
	wr32(d, C_DRV_FEATURES_SEL, 0);
	wr32(d, C_DRV_FEATURES, (uint32_t)f);
	wr32(d, C_DRV_FEATURES_SEL, 1);
	wr32(d, C_DRV_FEATURES, (uint32_t)(f >> 32));
}

static uint32_t vpci_queue_max(virtio_dev_t *d, unsigned index)
{
	wr16(d, C_QUEUE_SEL, (uint16_t)index);
	return index < QUEUES ? rd16(d, C_QUEUE_SIZE) : 0;
}

static int vpci_queue_set(virtio_dev_t *d, unsigned index, uint32_t size, uint64_t desc, uint64_t avail, uint64_t used)
{
	vpci_t *p = d->bus;
	wr16(d, C_QUEUE_SEL, (uint16_t)index);
	uint64_t bell = (uint64_t)rd16(d, C_QUEUE_NOTIFY) * p->notify_mul;
	if (index >= QUEUES || bell + 2 > p->notify_len) return -1;
	p->bell[index] = p->notify + bell;
	wr16(d, C_QUEUE_SIZE, (uint16_t)size);
	wr16(d, C_QUEUE_MSIX, NO_VECTOR);
	wr64(d, C_QUEUE_DESC, desc);
	wr64(d, C_QUEUE_DRIVER, avail);
	wr64(d, C_QUEUE_DEVICE, used);
	wr16(d, C_QUEUE_ENABLE, 1);
	return 0;
}

static void vpci_notify(virtio_dev_t *d, unsigned index)
{
	vpci_t *p = d->bus;
	smp_mb();
	reg_write16((uintptr_t)p->bell[index], (uint16_t)index);
}

/* reading it takes the reason back and lowers the line */
static uint32_t vpci_isr(virtio_dev_t *d) { return reg_read8((uintptr_t)((vpci_t *)d->bus)->isr); }

/* read again when the device changed it meanwhile */
static void vpci_config(virtio_dev_t *d, unsigned off, void *buf, unsigned len)
{
	vpci_t *p = d->bus;
	uintptr_t r = (uintptr_t)p->device + off;
	uint8_t gen;
	if (!p->device || off + len > p->device_len) { memset(buf, 0, len); return; }
	do {
		gen = rd8(d, C_GENERATION);
		smp_mb();
		if (len == 8) for (int i = 0; i < 2; i++) ((uint32_t *)buf)[i] = reg_read32(r + 4 * (unsigned)i);
		else if (len == 4) *(uint32_t *)buf = reg_read32(r);
		else if (len == 2) *(uint16_t *)buf = reg_read16(r);
		else for (unsigned i = 0; i < len; i++) ((uint8_t *)buf)[i] = reg_read8(r + i);
		smp_mb();
	} while (gen != rd8(d, C_GENERATION));
}

static const virtio_ops_t vpci_ops = {
	.status = vpci_status, .set_status = vpci_set_status,
	.features = vpci_features, .set_features = vpci_set_features,
	.queue_max = vpci_queue_max, .queue_set = vpci_queue_set,
	.notify = vpci_notify, .isr = vpci_isr, .config = vpci_config,
};

/* The registers a capability of the function describes, at least min bytes. */
static volatile uint8_t *cap_map(uint8_t b, uint8_t s, uint8_t f, uint8_t cap, uint32_t min, uint32_t *len)
{
	uint8_t bar = (uint8_t)pci_read32(b, s, f, (uint8_t)(cap + 4));
	uint32_t off = pci_read32(b, s, f, (uint8_t)(cap + 8));
	uint64_t base, size;
	uint32_t flags;
	*len = pci_read32(b, s, f, (uint8_t)(cap + 12));
	if (bar > 5 || *len < min || pci_func_resource(pci_func_index(b, s, f), bar, &base, &size, &flags) != 0) return NULL;
	if (!(flags & PCI_RES_MEM) || !base || off > size || *len > size - off) return NULL;
	return ioremap(base + off, *len, VM_READ | VM_WRITE | VM_NOCACHE | VM_DEVICE);
}

static int vpci_map(uint8_t b, uint8_t s, uint8_t f, virtio_dev_t *d, vpci_t *p)
{
	uint32_t len;
	uint8_t cap = (uint8_t)(pci_read32(b, s, f, 0x34) & 0xFC);
	if (!(pci_read16(b, s, f, 0x06) & 0x10)) return -1;            /* no capabilities */
	for (int guard = 0; cap && guard < 48; guard++) {
		uint32_t head = pci_read32(b, s, f, cap);
		uint8_t type = (head & 0xFF) == PCI_CAP_VNDR ? (uint8_t)(head >> 24) : 0;
		if (type == CAP_COMMON && !d->regs) d->regs = cap_map(b, s, f, cap, C_BYTES, &len);
		if (type == CAP_ISR && !p->isr) p->isr = cap_map(b, s, f, cap, 1, &len);
		if (type == CAP_DEVICE && !p->device) p->device = cap_map(b, s, f, cap, 1, &p->device_len);
		if (type == CAP_NOTIFY && !p->notify) {
			p->notify = cap_map(b, s, f, cap, 2, &p->notify_len);
			p->notify_mul = pci_read32(b, s, f, (uint8_t)(cap + 16));
		}
		cap = (uint8_t)(head >> 8 & 0xFC);
	}
	return d->regs && p->isr && p->notify ? 0 : -1;
}

static int vpci_probe(const pci_fn_t *fn)
{
	uint8_t b = fn->bus, s = fn->dev, f = fn->fn;
	virtio_dev_t d = { .ops = &vpci_ops, .version = 2, .sysfs_pci = 1 + (b << 8 | s << 3 | f) };
	vpci_t *p = kmalloc(sizeof *p);
	if (!p) return -1;
	memset(p, 0, sizeof *p);
	d.bus  = p;
	d.type = fn->device >= ID_MODERN ? fn->device - ID_MODERN : pci_read32(b, s, f, PCI_SUBSYSTEM) >> 16;
	pci_write16(b, s, f, PCI_COMMAND, pci_read16(b, s, f, PCI_COMMAND) | PCI_CMD_MEM | PCI_CMD_MASTER);
	int irq = arch_pci_intx(b, s, f);
	d.irq = irq > 0 ? (uint32_t)irq : 0;
	if (vpci_map(b, s, f, &d, p) != 0) {
		kprintf(KERN_WARN "virtio: %02x:%02x.%x has no registers of virtio 1.0\n", b, s, f);
		kfree(p);
		return -1;
	}
	return virtio_probe(&d);         /* refused: p stays with the mappings, one for each such device */
}

void virtio_pci_register(void)
{
	static const pci_id_t ids[] = {
		{ VENDOR_VIRTIO, ID_FIRST }, { VENDOR_VIRTIO, ID_FIRST + 1 },          /* net, blk: transitional */
		{ VENDOR_VIRTIO, ID_MODERN + VIRTIO_ID_NET }, { VENDOR_VIRTIO, ID_MODERN + VIRTIO_ID_BLOCK },
		{ 0, 0 },
	};
	static const pci_driver_t drv = { .name = "virtio-pci", .ids = ids, .probe = vpci_probe };
	pci_register_driver(&drv);
}
