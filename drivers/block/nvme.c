/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/pci.h>
#include <kernel/kout.h>
#include <kernel/sync.h>
#include <kernel/mm/heap.h>
#include <kernel/block.h>
#include <kernel/mm/vm.h>
#include <kernel/mm/buddy.h>
#include <kernel/lib/string.h>
#include <kernel/kprintf.h>
#include <kernel/hal.h>
#include <asm/mmu.h>
#include <kernel/init.h>

/*
 * NVMe controller (PCI class 01:08:02), polling. Resets + enables the
 * controller, builds the admin SQ/CQ, IDENTIFY controller + namespaces, then
 * one I/O SQ/CQ pair. NVM READ/WRITE complete by spinning on the CQ phase bit
 * (no MSI-X). Every controller has its own state, and every active namespace of
 * it is a block device: nvme0n1, nvme0n2, nvme1n1, numbered in bus order as
 * Linux probes them. QEMU's -device nvme exercises this path.
 */

#if defined(__x86_64__)

/* controller registers (BAR0) */
#define REG_CAP     0x00    /* 64-bit: MQES[15:0], DSTRD[35:32] */
#define REG_CC      0x14
#define REG_CSTS    0x1C
#define REG_AQA     0x24
#define REG_ASQ     0x28    /* 64-bit */
#define REG_ACQ     0x30    /* 64-bit */

#define CC_EN       (1u << 0)
#define CSTS_RDY    (1u << 0)
#define CSTS_CFS    (1u << 1)

/* admin opcodes */
#define ADM_IDENTIFY    0x06
#define ADM_CREATE_SQ   0x01
#define ADM_CREATE_CQ   0x05

/* I/O opcodes */
#define NVM_FLUSH   0x00
#define NVM_WRITE   0x01
#define NVM_READ    0x02

#define QDEPTH      64      /* entries per queue (admin + I/O) */
#define BOUNCE_ORDER 5
#define BOUNCE_BYTES (4096u << BOUNCE_ORDER)

typedef struct {
	uint32_t cdw0;          /* opcode | fuse | cid<<16 */
	uint32_t nsid;
	uint64_t rsvd;
	uint64_t mptr;
	uint64_t prp1;
	uint64_t prp2;
	uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
} __attribute__((packed)) sqe_t;

typedef struct {
	uint32_t dw0;
	uint32_t dw1;
	uint16_t sq_head;
	uint16_t sq_id;
	uint16_t cid;
	uint16_t status;        /* phase in bit 0 */
} __attribute__((packed)) cqe_t;

typedef struct {
	sqe_t   *sq;
	cqe_t   *cq;
	uint64_t sq_phys, cq_phys;
	volatile uint32_t *sq_db;
	volatile uint32_t *cq_db;
	uint16_t sq_tail;
	uint16_t cq_head;
	uint16_t phase;
	uint16_t cid;
} nvme_q_t;

typedef struct {
	volatile uint8_t *bar;
	uint32_t  dstrd;        /* doorbell stride in bytes */
	nvme_q_t  admin;
	nvme_q_t  io;
	uint64_t  bounce_phys;  /* contiguous DMA bounce, BOUNCE_BYTES */
	uint8_t  *bounce;
	uint64_t  prp_phys;     /* PRP list covering the bounce past its first page */
	int       nr;           /* nvme<nr> */
	int       dead;         /* a command never came back: see q_submit */
	mutex_t   lock;         /* the I/O queue and the bounce: its namespaces share them */
} nvme_t;

typedef struct {
	nvme_t   *ctrl;
	uint32_t  nsid;
	uint32_t  lba_shift;    /* log2(lba size) */
	block_device_t dev;
} nvme_ns_t;

static uint32_t rd32(nvme_t *n, uint32_t off)
{
	return *(volatile uint32_t *)(n->bar + off);
}
static void wr32(nvme_t *n, uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(n->bar + off) = v;
}
static uint64_t rd64(nvme_t *n, uint32_t off)
{
	return (uint64_t)rd32(n, off) | ((uint64_t)rd32(n, off + 4) << 32);
}
static void wr64(nvme_t *n, uint32_t off, uint64_t v)
{
	wr32(n, off, (uint32_t)v);
	wr32(n, off + 4, (uint32_t)(v >> 32));
}

static void *dma_page(uint64_t *phys)
{
	void *p = buddy_alloc(0);
	if (!p) return 0;
	memset((void *)PHYS_TO_VIRT((uint64_t)p), 0, 4096);
	*phys = (uint64_t)p;
	return (void *)PHYS_TO_VIRT((uint64_t)p);
}

static int q_alloc(nvme_t *n, nvme_q_t *q, int qid)
{
	uint64_t sp, cp;
	q->sq = dma_page(&sp);
	q->cq = dma_page(&cp);
	if (!q->sq || !q->cq) return -1;
	q->sq_phys = sp;
	q->cq_phys = cp;
	q->sq_tail = 0;
	q->cq_head = 0;
	q->phase = 1;
	q->cid = 0;
	q->sq_db = (volatile uint32_t *)(n->bar + 0x1000 + (2 * qid) * n->dstrd);
	q->cq_db = (volatile uint32_t *)(n->bar + 0x1000 + (2 * qid + 1) * n->dstrd);
	return 0;
}

static inline uint64_t tsc(void)
{
	uint32_t lo, hi;
	__asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
	return (uint64_t)hi << 32 | lo;
}

/* Thirty seconds at 3 GHz, more on anything slower: a drive doing its own recovery can
 * take that long, and a busy host can starve an emulated one for seconds. */
#define CQ_TIMEOUT_TSC (30000ULL * 3000000ULL)

/* submit one command and poll the CQ for its completion. returns the status
 * field (bits 15:1 are the status code; 0 = success). A completion for any other
 * command id is dropped. After a timeout the device may still write to the bounce at
 * any later moment, so nothing read from then on could be trusted: the controller is
 * given up on until reboot and every further command fails. */
static int q_submit(nvme_t *n, nvme_q_t *q, sqe_t *cmd)
{
	if (n->dead) return -1;
	uint16_t cid = q->cid++;
	cmd->cdw0 |= (uint32_t)cid << 16;
	q->sq[q->sq_tail] = *cmd;
	q->sq_tail = (q->sq_tail + 1) % QDEPTH;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	*q->sq_db = q->sq_tail;

	uint64_t t0 = tsc();
	for (;;) {
		cqe_t *c = &q->cq[q->cq_head];
		volatile uint16_t *st = (volatile uint16_t *)((uint8_t *)c + 14);
		while ((*st & 1) != q->phase) {
			if (tsc() - t0 > CQ_TIMEOUT_TSC) {
				kprintf(KERN_ERR "nvme%d: cq timeout, controller given up on\n", n->nr);
				n->dead = 1;
				return -1;
			}
			cpu_relax();
		}
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		uint16_t status = *st >> 1;
		uint16_t got = *(volatile uint16_t *)((uint8_t *)c + 12);
		q->cq_head = (q->cq_head + 1) % QDEPTH;
		if (q->cq_head == 0) q->phase ^= 1;
		*q->cq_db = q->cq_head;
		if (got == cid) return status & 0x7FF;
	}
}

/* Transfer nlb device blocks through the bounce. PRP2 is the second page, or the
 * list of all pages after the first when the transfer spans more than two. */
static int nvme_rw(nvme_ns_t *ns, int write, uint64_t lba, uint32_t nlb)
{
	nvme_t *n = ns->ctrl;
	uint32_t bytes = nlb << ns->lba_shift;
	sqe_t cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.cdw0 = write ? NVM_WRITE : NVM_READ;
	cmd.nsid = ns->nsid;
	cmd.prp1 = n->bounce_phys;
	if (bytes > 8192) cmd.prp2 = n->prp_phys;
	else if (bytes > 4096) cmd.prp2 = n->bounce_phys + 4096;
	cmd.cdw10 = (uint32_t)lba;
	cmd.cdw11 = (uint32_t)(lba >> 32);
	cmd.cdw12 = nlb - 1;            /* 0-based block count */
	return q_submit(n, &n->io, &cmd);
}

static int nvme_flush(block_device_t *dev)
{
	nvme_ns_t *ns = dev->priv;
	nvme_t *n = ns->ctrl;
	sqe_t cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.cdw0 = NVM_FLUSH;
	cmd.nsid = ns->nsid;
	mutex_lock(&n->lock);
	int r = q_submit(n, &n->io, &cmd);
	mutex_unlock(&n->lock);
	return r;
}

/* The block layer counts 512-byte sectors; the namespace may use larger blocks. A
 * request is widened to whole device blocks and the wanted part copied out, so a
 * sector read on a 4 KB drive cannot ask the device for zero blocks. */
static int nvme_read(block_device_t *dev, uint64_t lba, void *buf, uint64_t count)
{
	nvme_ns_t *ns = dev->priv;
	nvme_t *n = ns->ctrl;
	uint32_t sec_per_lb = (1u << ns->lba_shift) / 512;
	uint8_t *out = buf;
	while (count) {
		uint32_t in = (uint32_t)(lba & (sec_per_lb - 1));
		uint64_t want = in + count;
		uint32_t max = BOUNCE_BYTES / 512;
		uint32_t secs = want > max ? max : (uint32_t)want;
		uint32_t nlb = (secs + sec_per_lb - 1) / sec_per_lb;
		if (nlb << ns->lba_shift > BOUNCE_BYTES) nlb = BOUNCE_BYTES >> ns->lba_shift;
		mutex_lock(&n->lock);
		if (nvme_rw(ns, 0, lba / sec_per_lb, nlb) != 0) { mutex_unlock(&n->lock); return -1; }
		uint64_t have = (uint64_t)nlb * sec_per_lb - in;
		if (have > count) have = count;
		memcpy(out, n->bounce + (uint64_t)in * 512, (size_t)have * 512);
		mutex_unlock(&n->lock);
		out += have * 512; lba += have; count -= have;
	}
	return 0;
}

static int nvme_write(block_device_t *dev, uint64_t lba, const void *buf, uint64_t count)
{
	nvme_ns_t *ns = dev->priv;
	nvme_t *n = ns->ctrl;
	uint32_t sec_per_lb = (1u << ns->lba_shift) / 512;
	const uint8_t *in = buf;
	if ((lba | count) & (sec_per_lb - 1)) return -1;    /* no partial device block */
	while (count) {
		uint32_t secs = count > BOUNCE_BYTES / 512 ? BOUNCE_BYTES / 512 : (uint32_t)count;
		secs -= secs % sec_per_lb;
		mutex_lock(&n->lock);
		memcpy(n->bounce, in, (size_t)secs * 512);
		int r = nvme_rw(ns, 1, lba / sec_per_lb, secs / sec_per_lb);
		mutex_unlock(&n->lock);
		if (r != 0) return -1;
		in += (uint64_t)secs * 512; lba += secs; count -= secs;
	}
	return 0;
}

/* IDENTIFY into the page at idphys: cns 1 the controller, 0 the namespace */
static int nvme_identify(nvme_t *n, uint32_t cns, uint32_t nsid, uint64_t idphys)
{
	sqe_t c;
	memset(&c, 0, sizeof(c));
	c.cdw0 = ADM_IDENTIFY;
	c.nsid = nsid;
	c.prp1 = idphys;
	c.cdw10 = cns;
	return q_submit(n, &n->admin, &c);
}

/* One namespace as a disk, from its IDENTIFY data. 0 when it is one. */
static int nvme_add_ns(nvme_t *n, uint32_t nsid, const uint8_t *id, const char *serial, int cache,
                       const pci_fn_t *f)
{
	uint64_t nsze = *(const uint64_t *)(id + 0);    /* NSZE: size in logical blocks */
	if (!nsze) return -1;                           /* inactive */
	uint8_t  flbas = id[26] & 0xF;                  /* formatted LBA index */
	uint32_t lbaf = *(const uint32_t *)(id + 128 + flbas * 4);
	uint32_t shift = (lbaf >> 16) & 0xFF;           /* LBADS: log2 of LBA bytes */
	if (shift < 9) shift = 9;
	if (shift > 12) {                       /* larger than one page of bounce can carry */
		kprintf(KERN_ERR "nvme%d: namespace %u unusable (lba shift %u)\n", n->nr, nsid, shift);
		return -1;
	}
	nvme_ns_t *ns = kmalloc(sizeof(*ns));
	if (!ns) return -1;
	memset(ns, 0, sizeof(*ns));
	ns->ctrl = n;
	ns->nsid = nsid;
	ns->lba_shift = shift;
	block_device_t *d = &ns->dev;
	kout_t o;
	kout_init(&o, d->name, sizeof(d->name));
	kout_s(&o, "nvme"); kout_u(&o, (uint64_t)n->nr); kout_s(&o, "n"); kout_u(&o, nsid);
	memcpy(d->serial, serial, sizeof(d->serial));
	d->size_blocks = nsze << (shift - 9);           /* expose in 512-byte units */
	d->lba_size = 1u << shift;
	d->cache = (uint8_t)cache;
	d->read  = nvme_read;
	d->write = nvme_write;
	d->flush = nvme_flush;
	d->priv  = ns;
	/* Linux's place for it: the controller nvme<nr> (class nvme) in its PCI function */
	d->sysfs_pci = 1 + ((f->bus << 8) | (f->dev << 3) | f->fn);
	kout_init(&o, d->sysfs_dir, sizeof(d->sysfs_dir));
	kout_s(&o, "nvme/nvme"); kout_u(&o, (uint64_t)n->nr);
	if (block_device_register(d) != 0) { kfree(ns); return -1; }
	kprintf(KERN_INFO "nvme: %s %lu sectors (lba %u)\n", d->name, (unsigned long)d->size_blocks, d->lba_size);
	return 0;
}

/* The controller enabled with its admin and I/O queues and its bounce; 0. What
 * it was given stays its own if it fails half way: it may still write there. */
static int nvme_start(nvme_t *n)
{
	uint64_t cap = rd64(n, REG_CAP);
	n->dstrd = 4u << ((cap >> 32) & 0xF);     /* doorbell stride */

	/* disable, then wait for !RDY */
	wr32(n, REG_CC, rd32(n, REG_CC) & ~CC_EN);
	for (uint64_t g = 0; g < 200000000UL; g++)
		if (!(rd32(n, REG_CSTS) & CSTS_RDY)) break;

	/* admin queues */
	if (q_alloc(n, &n->admin, 0) != 0) return -1;
	wr32(n, REG_AQA, ((QDEPTH - 1) << 16) | (QDEPTH - 1));
	wr64(n, REG_ASQ, n->admin.sq_phys);
	wr64(n, REG_ACQ, n->admin.cq_phys);

	/* CC: IOSQES=6 (64 B), IOCQES=4 (16 B), MPS=0 (4 KB), enable */
	wr32(n, REG_CC, (6u << 16) | (4u << 20) | CC_EN);
	for (uint64_t g = 0; ; g++) {
		uint32_t s = rd32(n, REG_CSTS);
		if (s & CSTS_RDY) break;
		if (s & CSTS_CFS) { kprintf(KERN_ERR "nvme%d: fatal status\n", n->nr); return -1; }
		if (g > 200000000UL) { kprintf(KERN_ERR "nvme%d: enable timeout\n", n->nr); return -1; }
	}

	/* I/O CQ (qid 1) */
	sqe_t c;
	if (q_alloc(n, &n->io, 1) != 0) return -1;
	memset(&c, 0, sizeof(c));
	c.cdw0 = ADM_CREATE_CQ;
	c.prp1 = n->io.cq_phys;
	c.cdw10 = ((QDEPTH - 1) << 16) | 1;             /* qsize-1 | qid */
	c.cdw11 = 1;                                    /* PC=1 (physically contiguous) */
	if (q_submit(n, &n->admin, &c) != 0) { kprintf(KERN_ERR "nvme%d: create cq failed\n", n->nr); return -1; }

	/* I/O SQ (qid 1, points at CQ 1) */
	memset(&c, 0, sizeof(c));
	c.cdw0 = ADM_CREATE_SQ;
	c.prp1 = n->io.sq_phys;
	c.cdw10 = ((QDEPTH - 1) << 16) | 1;
	c.cdw11 = (1u << 16) | 1;                       /* CQID=1 | PC=1 */
	if (q_submit(n, &n->admin, &c) != 0) { kprintf(KERN_ERR "nvme%d: create sq failed\n", n->nr); return -1; }

	void *bnc = buddy_alloc(BOUNCE_ORDER);
	if (!bnc) return -1;
	n->bounce_phys = (uint64_t)bnc;
	n->bounce = (uint8_t *)PHYS_TO_VIRT(n->bounce_phys);
	uint64_t *prp = dma_page(&n->prp_phys);
	if (!prp) return -1;
	for (uint32_t i = 1; i < BOUNCE_BYTES / 4096; i++)
		prp[i - 1] = n->bounce_phys + (uint64_t)i * 4096;
	return 0;
}

#define NVME_NS_LOOK 256     /* namespace ids tried: NN may say thousands, all but a few inactive */

static int nvme_probe(const pci_fn_t *f)
{
	static int nctrl;                       /* probing is one at a time, at boot */
	uint16_t cmd = pci_read16(f->bus, f->dev, f->fn, PCI_COMMAND);
	pci_write16(f->bus, f->dev, f->fn, PCI_COMMAND, cmd | PCI_CMD_MEM | PCI_CMD_MASTER);

	uint64_t bar = pci_read32(f->bus, f->dev, f->fn, PCI_BAR0) & ~0xFUL;
	bar |= (uint64_t)pci_read32(f->bus, f->dev, f->fn, PCI_BAR1) << 32;
	nvme_t *n = bar ? kmalloc(sizeof(*n)) : NULL;
	if (!n) return -1;
	memset(n, 0, sizeof(*n));
	n->lock = (mutex_t)MUTEX_INIT;
	n->nr = nctrl++;                        /* a controller that fails keeps its number, as on Linux */
	n->bar = ioremap(bar, 0x4000, VM_READ | VM_WRITE | VM_NOCACHE | VM_DEVICE);

	uint64_t idphys;
	uint8_t *id = dma_page(&idphys);
	if (!n->bar || !id || nvme_start(n) != 0) return -1;
	if (nvme_identify(n, 1, 0, idphys) != 0) { kprintf(KERN_ERR "nvme%d: identify ctrl failed\n", n->nr); return -1; }
	char serial[48];
	memset(serial, 0, sizeof(serial));
	block_copy_serial(serial, sizeof(serial), (const char *)id + 4, 20);
	int cache = id[525] & 1 ? BLOCK_CACHE_BACK : BLOCK_CACHE_THROUGH;   /* VWC: a volatile write cache */
	uint32_t nn = *(uint32_t *)(id + 516), found = 0;                   /* NN: the highest namespace id */
	for (uint32_t i = 1; i <= nn && i <= NVME_NS_LOOK; i++) {
		memset(id, 0, 4096);
		if (nvme_identify(n, 0, i, idphys) != 0) {
			if (n->dead) return -1;                 /* its late answer may still land in this page */
			continue;
		}
		if (nvme_add_ns(n, i, id, serial, cache, f) == 0) found++;
	}
	if (!found) kprintf(KERN_WARN "nvme%d: no usable namespace\n", n->nr);
	buddy_free(idphys, 0);
	return 0;
}

void nvme_init(void)
{
	static const pci_driver_t drv = { .name = "nvme", .probe = nvme_probe, .cls = 0x010802 };
	pci_register_driver(&drv);
}

#else
void nvme_init(void) {}
#endif
