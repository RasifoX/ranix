/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/block.h>
#include <kernel/errno.h>
#include <kernel/hal.h>
#include <kernel/pci.h>
#include <kernel/lib/string.h>
#include <kernel/kprintf.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/heap.h>
#include <kernel/lib/fwcheck.h>
#include <kernel/lib/rootspec.h>
#include <asm/mmu.h>
#include <drivers/block/virtio_blk.h>

/*
 * virtio-blk legacy (spec 0.9.5) over PCI.
 * PCI vendor=0x1AF4 device=0x1001.
 * Uses BAR0 I/O port space, split-ring virtqueue, polling mode.
 */

/* ── virtio legacy I/O register offsets ─────────────────────── */
#define VIRTIO_DEV_FEATURES   0x00
#define VIRTIO_DRV_FEATURES   0x04
#define VIRTIO_QUEUE_ADDR     0x08   /* queue physical page number */
#define VIRTIO_QUEUE_SIZE     0x0C   /* 16-bit R */
#define VIRTIO_QUEUE_SEL      0x0E   /* 16-bit W */
#define VIRTIO_QUEUE_NOTIFY   0x10   /* 16-bit W */
#define VIRTIO_STATUS         0x12   /* 8-bit RW */
#define VIRTIO_ISR            0x13   /* 8-bit R */
#define VIRTIO_CFG_CAPACITY   0x14   /* 64-bit, device-specific */

#define VIRTIO_STATUS_ACK     0x01
#define VIRTIO_STATUS_DRIVER  0x02
#define VIRTIO_STATUS_OK      0x04
#define VIRTIO_STATUS_FAILED  0x80

/* ── virtio split ring ───────────────────────────────────────── */

#define VRING_DESC_F_NEXT     1
#define VRING_DESC_F_WRITE    2   /* device writes this descriptor */
#define VRING_AVAIL_F_NO_INTERRUPT 1

typedef struct {
	uint64_t addr;
	uint32_t len;
	uint16_t flags;
	uint16_t next;
} __attribute__((packed)) vring_desc_t;

typedef struct {
	uint16_t flags;
	uint16_t idx;
	uint16_t ring[];      /* the queue's size, as the device has it */
} __attribute__((packed)) vring_avail_t;

typedef struct {
	uint32_t id;
	uint32_t len;
} __attribute__((packed)) vring_used_elem_t;

typedef struct {
	uint16_t flags;
	uint16_t idx;
	vring_used_elem_t ring[];
} __attribute__((packed)) vring_used_t;

/* ── blk request header ──────────────────────────────────────── */
#define VIRTIO_BLK_T_IN   0   /* read */
#define VIRTIO_BLK_T_OUT  1   /* write */
#define VIRTIO_BLK_T_FLUSH 4  /* completed writes to stable storage (needs F_FLUSH) */

#define VIRTIO_BLK_F_FLUSH (1u << 9)   /* the device may cache writes, and takes T_FLUSH */

typedef struct {
	uint32_t type;
	uint32_t ioprio;
	uint64_t sector;
} __attribute__((packed)) virtio_blk_req_t;

/* ── driver state ────────────────────────────────────────────── */

#define VBLK_MAX_SECT 128   /* 64 KB a request: within QEMU's seg_max / size_max */
#define VBLK_WAIT_NS  120000000000ULL   /* a flush may push a host's whole page cache to a slow disk */

/* One disk. Its rings, bounce buffer and lock (block.c's, per device) are its
 * own, so requests to different disks run side by side. */
typedef struct {
	uint16_t iobase;
	uint16_t where;          /* its PCI function: bus << 8 | dev << 3 | fn */
	uint16_t qsz;            /* the device's queue size */

	vring_desc_t  *desc;
	vring_avail_t *avail;
	vring_used_t  *used;

	uint8_t *req_page;       /* request header and status byte */
	uint8_t *data;           /* bounce buffer, VBLK_MAX_SECT sectors */

	uint16_t last_used_idx;
	int      o_ring, o_data; /* the blocks ring and data are */
	int      failed;         /* a request was never answered: no more are sent */
	block_device_t dev;
} vblk_priv_t;

/* ── port I/O helpers ────────────────────────────────────────── */
#if defined(__x86_64__)
#include <asm/io.h>
static void     vio_outb(uint16_t base, uint8_t  reg, uint8_t  v) { outb((uint16_t)(base+reg), v); }
static void     vio_outw(uint16_t base, uint8_t  reg, uint16_t v) { outw((uint16_t)(base+reg), v); }
static void     vio_outl(uint16_t base, uint8_t  reg, uint32_t v) { outl((uint16_t)(base+reg), v); }
static uint8_t  vio_inb(uint16_t base,  uint8_t  reg) { return inb((uint16_t)(base+reg)); }
static uint16_t vio_inw(uint16_t base,  uint8_t  reg) { return inw((uint16_t)(base+reg)); }
#else
static void     vio_outb(uint16_t b, uint8_t r, uint8_t  v)  { (void)b;(void)r;(void)v; }
static void     vio_outw(uint16_t b, uint8_t r, uint16_t v)  { (void)b;(void)r;(void)v; }
static void     vio_outl(uint16_t b, uint8_t r, uint32_t v)  { (void)b;(void)r;(void)v; }
static uint8_t  vio_inb(uint16_t b,  uint8_t r)  { (void)b;(void)r; return 0; }
static uint16_t vio_inw(uint16_t b,  uint8_t r)  { (void)b;(void)r; return 0; }
#endif

/* ── read and write ────────────────────────────────────────────
 * One request carries up to VBLK_MAX_SECT sectors through a contiguous bounce
 * buffer: header, data, status, as Linux's virtio_blk queues a whole bio. It
 * sent one 512-byte sector per request and waited for each, so a page was
 * eight round trips to the host and dpkg's fsyncs held a CPU for seconds
 * (softlockup reports during apt install). One request in flight; the wait
 * for it sleeps after a short spin. */

static int vblk_used_moved(void *arg)
{
	vblk_priv_t *p = arg;
	return *(volatile uint16_t *)&p->used->idx != p->last_used_idx;
}

/* Send the request in req_page, with len bytes of the bounce buffer as its data
 * (0: none, a flush), and wait for the device's answer. */
static int vblk_request(vblk_priv_t *p, uint32_t type, uint64_t lba, uint32_t len)
{
	if (p->failed) return -EIO;
	virtio_blk_req_t *hdr  = (virtio_blk_req_t *)p->req_page;
	uint8_t          *stat = p->req_page + 16;
	hdr->type   = type;
	hdr->ioprio = 0;
	hdr->sector = lba;
	*stat       = 0xFF;

	uint64_t phys_req = VIRT_TO_PHYS((uint64_t)p->req_page);
	int n = 0;
	p->desc[n].addr  = phys_req;               /* header: the device reads it */
	p->desc[n].len   = 16;
	p->desc[n].flags = VRING_DESC_F_NEXT;
	p->desc[n].next  = 1;
	n++;
	if (len) {
		p->desc[n].addr  = VIRT_TO_PHYS((uint64_t)p->data);
		p->desc[n].len   = len;                /* read by the device on a write */
		p->desc[n].flags = VRING_DESC_F_NEXT | (type == VIRTIO_BLK_T_IN ? VRING_DESC_F_WRITE : 0);
		p->desc[n].next  = 2;
		n++;
	}
	p->desc[n].addr  = phys_req + 16;          /* status: the device writes it */
	p->desc[n].len   = 1;
	p->desc[n].flags = VRING_DESC_F_WRITE;
	p->desc[n].next  = 0;

	uint16_t avail_idx = p->avail->idx;
	p->avail->ring[avail_idx % p->qsz] = 0;
	__asm__ volatile("" ::: "memory");
	p->avail->idx = (uint16_t)(avail_idx + 1);
	__asm__ volatile("" ::: "memory");
	vio_outw(p->iobase, VIRTIO_QUEUE_NOTIFY, 0);

	/* a short spin, then sleep (block_wait): a CPU spinning here starves
	 * the host thread that serves the queue (12-21: 5-15 s per request in
	 * a loaded TCG boot, softlockups the whole time) */
	if (block_wait(vblk_used_moved, p, VBLK_WAIT_NS) != 0) {
		/* The device still owns the buffers. Its late answer would pass for the
		 * next request's, with the wrong data: there is no next request. */
		p->failed = 1;
		kprintf(KERN_ERR "virtio_blk: %s: no answer (type %u, lba %llu), disk given up\n",
		        p->dev.name, type, lba);
		return -EIO;
	}
	p->last_used_idx = p->used->idx;
	__asm__ volatile("" ::: "memory");
	if (*stat != 0) {
		kprintf(KERN_ERR "virtio_blk: %s: %s error lba=%llu status=%u\n", p->dev.name,
		        type == VIRTIO_BLK_T_FLUSH ? "flush" : type == VIRTIO_BLK_T_OUT ? "write" : "read", lba, *stat);
		return -EIO;
	}
	return 0;
}

static int vblk_xfer(vblk_priv_t *p, int write, uint64_t lba, uint8_t *buf, uint64_t count)
{
	while (count) {
		uint32_t n = count < VBLK_MAX_SECT ? (uint32_t)count : VBLK_MAX_SECT;
		if (write) memcpy(p->data, buf, (size_t)n * 512);
		int r = vblk_request(p, write ? VIRTIO_BLK_T_OUT : VIRTIO_BLK_T_IN, lba, n * 512);
		if (r) return r;
		if (!write) memcpy(buf, p->data, (size_t)n * 512);
		lba += n; buf += (size_t)n * 512; count -= n;
	}
	return 0;
}

static int vblk_flush(block_device_t *dev)
{
	return vblk_request(dev->priv, VIRTIO_BLK_T_FLUSH, 0, 0);
}

static int vblk_read(block_device_t *dev, uint64_t lba, void *buf, uint64_t count)
{
	return vblk_xfer(dev->priv, 0, lba, buf, count);
}

static int vblk_write(block_device_t *dev, uint64_t lba, const void *buf, uint64_t count)
{
	return vblk_xfer(dev->priv, 1, lba, (uint8_t *)buf, count);
}

/* ── init ────────────────────────────────────────────────────── */

#if defined(__x86_64__)
static void *vblk_pages(uint32_t bytes, int *order)
{
	*order = 0;
	while ((4096u << *order) < bytes) (*order)++;
	void *phys = buddy_alloc(*order);
	if (!phys) return NULL;
	void *v = (void *)PHYS_TO_VIRT((uint64_t)phys);
	memset(v, 0, (size_t)4096 << *order);
	return v;
}

static void vblk_free(void *v, int order)
{
	if (v) buddy_free(VIRT_TO_PHYS((uint64_t)v), order);
}

static int vblk_probe(const pci_fn_t *f)
{
	static int ndisks;                       /* probing is one at a time, at boot */
	uint16_t cmd = pci_read16(f->bus, f->dev, f->fn, PCI_COMMAND);
	pci_write16(f->bus, f->dev, f->fn, PCI_COMMAND, cmd | PCI_CMD_IO | PCI_CMD_MASTER);

	/* BAR0: I/O space, bit 0 = 1, bits 31:2 = base */
	uint16_t iobase = (uint16_t)(pci_read32(f->bus, f->dev, f->fn, PCI_BAR0) & 0xFFFC);

	/* legacy virtio init sequence */
	vio_outb(iobase, VIRTIO_STATUS, 0);                                      /* reset */
	vio_outb(iobase, VIRTIO_STATUS, VIRTIO_STATUS_ACK);
	vio_outb(iobase, VIRTIO_STATUS, VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER);

	/* Only what this driver does may be accepted: it said yes to everything,
	 * F_FLUSH too, so the host cached writes and waited for a flush that never
	 * came. A device that does not offer F_FLUSH writes through. */
	uint32_t features = vio_inw(iobase, VIRTIO_DEV_FEATURES) & VIRTIO_BLK_F_FLUSH;
	vio_outl(iobase, VIRTIO_DRV_FEATURES, features);

	/* capacity (2 x 32-bit little-endian, device-specific region at +0x14) */
	uint32_t cap_lo = inl((uint16_t)(iobase + VIRTIO_CFG_CAPACITY));
	uint32_t cap_hi = inl((uint16_t)(iobase + VIRTIO_CFG_CAPACITY + 4));
	uint64_t capacity = ((uint64_t)cap_hi << 32) | cap_lo;

	/* queue 0: a legacy device's size is fixed and the ring's layout follows
	 * from it, so the ring is allocated for what the device says */
	vio_outw(iobase, VIRTIO_QUEUE_SEL, 0);
	uint16_t qsz = vio_inw(iobase, VIRTIO_QUEUE_SIZE);
	uint32_t used_off, bytes = fw_vring_bytes(qsz, 4096, &used_off);
	int o_ring = 0, o_req = 0, o_data = 0;
	vblk_priv_t *p = kmalloc(sizeof(*p));
	uint8_t *ring = bytes ? vblk_pages(bytes, &o_ring) : NULL;
	uint8_t *req = vblk_pages(4096, &o_req), *data = vblk_pages(VBLK_MAX_SECT * 512, &o_data);
	if (qsz < 3 || !p || !ring || !req || !data) {
		kprintf(KERN_ERR "virtio_blk: %02x:%02x.%u: queue of %u entries: %s\n", f->bus, f->dev, f->fn, qsz,
		        bytes && qsz >= 3 ? "out of memory" : "not usable");
		vio_outb(iobase, VIRTIO_STATUS, VIRTIO_STATUS_FAILED);
		vblk_free(ring, o_ring); vblk_free(req, o_req); vblk_free(data, o_data);
		kfree(p);
		return -1;
	}
	memset(p, 0, sizeof(*p));
	p->iobase   = iobase;
	p->where    = (uint16_t)(f->bus << 8 | f->dev << 3 | f->fn);
	p->qsz      = qsz;
	p->desc     = (vring_desc_t *)ring;
	p->avail    = (vring_avail_t *)(ring + (uint32_t)qsz * sizeof(vring_desc_t));
	p->used     = (vring_used_t *)(ring + used_off);
	p->req_page = req;
	p->data     = data;
	p->o_ring   = o_ring;
	p->o_data   = o_data;
	/* Polled driver: an unacknowledged interrupt would hold a shared PCI line
	 * asserted and storm whichever device enabled it. */
	p->avail->flags = VRING_AVAIL_F_NO_INTERRUPT;

	vio_outl(iobase, VIRTIO_QUEUE_ADDR, (uint32_t)(VIRT_TO_PHYS((uint64_t)ring) / 4096));
	vio_outb(iobase, VIRTIO_STATUS,
	         VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER | VIRTIO_STATUS_OK);

	block_device_t *d = &p->dev;
	rootspec_linux_disk("vblk0", ndisks, d->name, sizeof(d->name));   /* vda, vdb, ...: udev's rules match vd* */
	d->size_blocks = capacity;
	d->read        = vblk_read;
	d->write       = vblk_write;
	d->flush       = features & VIRTIO_BLK_F_FLUSH ? vblk_flush : NULL;
	d->cache       = features & VIRTIO_BLK_F_FLUSH ? BLOCK_CACHE_BACK : BLOCK_CACHE_THROUGH;
	d->priv        = p;
	if (block_device_register(d) != 0) return -1;   /* the device is live: its memory stays */
	ndisks++;
	kprintf(KERN_INFO "virtio_blk: %s %llu MB at io 0x%x\n", d->name, capacity >> 11, iobase);
	return 0;
}
#endif

int virtio_blk_pci_where(const block_device_t *dev)
{
	return dev->read == vblk_read ? ((const vblk_priv_t *)dev->priv)->where : -1;
}

/* The disk is reset and reaches no memory after this. Its rings stay allocated
 * when it does not say so. */
void virtio_blk_pci_release(block_device_t *dev)
{
	vblk_priv_t *p = dev->priv;
	vio_outb(p->iobase, VIRTIO_STATUS, 0);
	if (vio_inb(p->iobase, VIRTIO_STATUS) != 0) return;
#if defined(__x86_64__)
	vblk_free(p->desc, p->o_ring);
	vblk_free(p->req_page, 0);
	vblk_free(p->data, p->o_data);
#endif
	p->desc = NULL;
	p->req_page = p->data = NULL;
}

void virtio_blk_init(void)
{
#if !defined(__x86_64__)
	kprintf(KERN_DEBUG "virtio_blk: not available on this arch\n");
#else
	static const pci_id_t ids[] = { { 0x1AF4, 0x1001 }, { 0, 0 } };
	static const pci_driver_t drv = { "virtio-pci", ids, vblk_probe };
	if (!pci_register_driver(&drv)) kprintf(KERN_DEBUG "virtio_blk: not found\n");
#endif
}
