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
#include <kernel/kexec.h>
#include <kernel/time.h>
#include <kernel/hal.h>
#include <asm/mmu.h>
#include <kernel/init.h>
#include <kernel/errno.h>
#include <drivers/block/nvme.h>
#include <drivers/block/nvmeq.h>
#include <kernel/sleep.h>

/*
 * NVMe disks (PCI class 01:08:02), polling. Finds the controllers and what is
 * behind them; the queues are drivers/block/nvmeq.c. Every controller has its own
 * state, and every active namespace of it is a block device: nvme0n1, nvme0n2,
 * nvme1n1, numbered in bus order as Linux probes them. QEMU's -device nvme
 * exercises this path. With CONFIG_DOMAIN a disk can be moved from here to
 * drivers/block/disk.c, which starts its driver again when it breaks.
 */

#if defined(__x86_64__)

#define REG_CAP     0x00    /* 64-bit: TO[31:24], in half seconds */
#define REG_CC      0x14
#define REG_CSTS    0x1C
#define CC_EN       (1u << 0)
#define CSTS_RDY    (1u << 0)
#define ANSWER_NS   30000000000ULL  /* a drive doing its own recovery can take that long, and a busy host can starve an emulated one for seconds */

typedef struct {
	nvmeq_t    q;
	disk_env_t env;
	disk_ask_t ask;         /* the request under way */
	uint8_t   *pool;        /* its data */
	uint64_t   regs_phys;
	uint32_t   max_bytes;   /* in one request: the pool, or less when the controller says so */
	int        where;       /* its PCI function */
	int        nr;          /* nvme<nr> */
	int        disks;
	int        rest;        /* its deepest power state for doing nothing, 0: none */
	pm_ops_t   pm;
	int        dead;        /* a command never came back: see nvme_wait */
	mutex_t    lock;        /* the queues and the pool: its namespaces share them */
} nvme_t;

typedef struct {
	nvme_t   *ctrl;
	uint32_t  nsid;
	uint32_t  lba_shift;    /* log2(lba size) */
	block_device_t dev;
} nvme_ns_t;

static uint32_t rd32(nvme_t *n, uint32_t off)
{
	return *(volatile uint32_t *)(n->env.reg[DISK_REG_COMMON] + off);
}
static void wr32(nvme_t *n, uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(n->env.reg[DISK_REG_COMMON] + off) = v;
}

static void *dma_pages(int order, uint64_t *phys)
{
	void *p = buddy_alloc(order);
	*phys = (uint64_t)p;
	return p ? memset((void *)PHYS_TO_VIRT((uint64_t)p), 0, (size_t)4096 << order) : NULL;
}

static long nvme_dma_on(void *cookie)
{
	int w = ((nvme_t *)cookie)->where;
	uint8_t bus = (uint8_t)(w >> 8), dev = (uint8_t)(w >> 3) & 31, fn = (uint8_t)w & 7;
	pci_write16(bus, dev, fn, PCI_COMMAND, (uint16_t)(pci_read16(bus, dev, fn, PCI_COMMAND) | PCI_CMD_MASTER));
	return 0;
}

typedef struct { nvme_t *n; int answer; } wait_t;
static int nvme_looks(void *arg)      { wait_t *w = arg; return (w->answer = nvmeq_look(&w->n->q, w->n->ask.seq)) != 0; }
static int nvme_identified(void *arg) { wait_t *w = arg; return (w->answer = nvmeq_identified(&w->n->q)) != 0; }

/* 0, or -EIO. After a timeout the device may still write to the pool at any later
 * moment, so nothing read from then on could be trusted: the controller is given
 * up on until reboot and every further command fails. */
static int nvme_wait(nvme_t *n, int (*done)(void *arg))
{
	wait_t w = { .n = n };
	if (n->dead) return -EIO;
	if (block_wait_spin(done, &w, ANSWER_NS, NVMEQ_SPIN_NS) == 0 && (w.answer == 1 || w.answer == -EIO)) return w.answer == 1 ? 0 : -EIO;
	kprintf(KERN_ERR "nvme%d: no answer, controller given up on\n", n->nr);
	n->dead = 1;
	return -EIO;
}

/* One request, its data in the pool. Under the controller's lock. */
static int nvme_request(nvme_ns_t *ns, uint32_t op, uint64_t sector, uint32_t bytes)
{
	nvme_t *n = ns->ctrl;
	if (n->dead) return -EIO;
	if (!++n->ask.seq) n->ask.seq = 1;
	n->ask.op = op;
	n->ask.sector = sector;
	n->ask.bytes = bytes;
	n->ask.unit = ns->nsid;
	n->ask.shift = ns->lba_shift;
	int r = nvmeq_ask(&n->q, n->ask.seq);
	return r == 1 ? 0 : r ? -EIO : nvme_wait(n, nvme_looks);
}

static int nvme_flush(block_device_t *dev)
{
	nvme_ns_t *ns = dev->priv;
	mutex_lock(&ns->ctrl->lock);
	int r = nvme_request(ns, DISK_FLUSH, 0, 0);
	mutex_unlock(&ns->ctrl->lock);
	return r;
}

/* The block layer counts 512-byte sectors; the namespace may use larger blocks. A
 * read is widened to whole device blocks and the wanted part copied out, so a
 * sector read on a 4 KB drive cannot ask the device for zero blocks. */
static int nvme_read(block_device_t *dev, uint64_t lba, void *buf, uint64_t count)
{
	nvme_ns_t *ns = dev->priv;
	nvme_t *n = ns->ctrl;
	uint8_t *out = buf;
	while (count) {
		uint32_t skip, take, bytes = disk_piece(lba, count, ns->lba_shift, n->max_bytes, &skip, &take);
		mutex_lock(&n->lock);
		int r = nvme_request(ns, DISK_READ, lba - skip, bytes);
		if (!r) memcpy(out, n->pool + (size_t)skip * 512, (size_t)take * 512);
		mutex_unlock(&n->lock);
		if (r) return r;
		out += (size_t)take * 512; lba += take; count -= take;
	}
	return 0;
}

static int nvme_write(block_device_t *dev, uint64_t lba, const void *buf, uint64_t count)
{
	nvme_ns_t *ns = dev->priv;
	nvme_t *n = ns->ctrl;
	const uint8_t *in = buf;
	if ((lba | count) & ((1u << (ns->lba_shift - 9)) - 1)) return -EINVAL;    /* no partial device block */
	while (count) {
		uint32_t skip, take, bytes = disk_piece(lba, count, ns->lba_shift, n->max_bytes, &skip, &take);
		mutex_lock(&n->lock);
		memcpy(n->pool, in, bytes);
		int r = nvme_request(ns, DISK_WRITE, lba, bytes);
		mutex_unlock(&n->lock);
		if (r) return r;
		in += bytes; lba += take; count -= take;
	}
	return 0;
}

/* IDENTIFY into the pool: what 1 the controller, 0 the namespace */
static int nvme_identify(nvme_t *n, uint32_t what, uint32_t nsid)
{
	if (n->dead) return -EIO;
	nvmeq_identify(&n->q, what, nsid);
	return nvme_wait(n, nvme_identified);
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
	if (shift > 12) {                       /* larger than a page of memory */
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
	n->disks++;
	kprintf(KERN_INFO "nvme: %s %lu sectors (lba %u)\n", d->name, (unsigned long)d->size_blocks, d->lba_size);
	return 0;
}

/* A sleeping machine: the deepest state in which it does no work (NVM Express base
 * specification, 8.4). A request that comes all the same takes it out of there by
 * itself, so nothing depends on the order; awake it is told to be quick again. */
static int nvme_rest(void *arg, int kind)
{
	nvme_t *n = arg;
	if (kind != SLEEP_S2IDLE) return -EBUSY;     /* S3 takes its queues, and nothing gives them back */
	if (!n->rest) return 0;
	mutex_lock(&n->lock);
	if (!n->dead) {
		nvmeq_power(&n->q, (uint32_t)n->rest);
		if (nvme_wait(n, nvme_identified)) kprintf(KERN_WARN "nvme%d: does not take power state %d\n", n->nr, n->rest);
	}
	mutex_unlock(&n->lock);
	return 0;
}
static void nvme_unrest(void *arg, int kind)
{
	nvme_t *n = arg;
	(void)kind;
	mutex_lock(&n->lock);
	if (!n->dead && n->rest) { nvmeq_power(&n->q, 0); nvme_wait(n, nvme_identified); }
	mutex_unlock(&n->lock);
}
static void nvme_rest_find(nvme_t *n, const uint8_t *id)
{
	for (int i = id[263] & 31; i > 0 && !n->rest; i--)          /* NPSS; NOPS in the state's descriptor */
		if (id[2048 + 32 * i + 3] & 2) n->rest = i;
	if (n->rest) kprintf(KERN_INFO "nvme%d: rests in power state %d while the machine sleeps\n", n->nr, n->rest);
	n->pm = (pm_ops_t){ .name = "nvme", .priv = n, .dev_suspend = nvme_rest, .dev_resume = nvme_unrest };
	pm_register(&n->pm);
}

/* kexec: the controller told to finish and write out what it holds (CC.SHN),
 * then off, so that it forgets the queues. IRQs are off, nobody submits. */
static nvme_t *live[8];
static void nvme_quiesce(void)
{
	for (int i = 0; i < 8 && live[i]; i++) {
		nvme_t *n = live[i];
		uint64_t end = mono_ns() + 5000000000ULL;
		wr32(n, REG_CC, (rd32(n, REG_CC) & ~(3u << 14)) | (1u << 14));
		while (((rd32(n, REG_CSTS) >> 2) & 3) != 2 && mono_ns() < end) cpu_relax();
		uint32_t shut = (rd32(n, REG_CSTS) >> 2) & 3;
		wr32(n, REG_CC, rd32(n, REG_CC) & ~CC_EN);
		while ((rd32(n, REG_CSTS) & CSTS_RDY) && mono_ns() < end) cpu_relax();
		kprintf(KERN_INFO "nvme%d: %s, %s\n", n->nr, shut == 2 ? "shut down" : "did not finish its shutdown",
		        rd32(n, REG_CSTS) & CSTS_RDY ? "still ready" : "off");
	}
}

/* The controller out of its reset, with its queues; 0. What it was given stays
 * its own if it fails half way: it may still write there. */
static int nvme_start(nvme_t *n)
{
	uint64_t patience = (uint64_t)(rd32(n, REG_CAP) >> 24) * 500000000ULL, end;
	int r;
	if (patience < 5000000000ULL) patience = 5000000000ULL;
	n->pool = dma_pages(NVMEQ_POOL_ORDER, &n->env.pool_bus);
	n->env.mem = dma_pages(NVMEQ_MEM_ORDER, &n->env.mem_bus);
	if (!n->pool || !n->env.mem) return -ENOMEM;
	n->env.ask = &n->ask;
	n->env.pool_len = n->max_bytes = 4096u << NVMEQ_POOL_ORDER;
	n->env.mem_len = 4096u << NVMEQ_MEM_ORDER;
	n->env.dma_on = nvme_dma_on;
	n->env.cookie = n;
	for (end = mono_ns() + patience; (r = nvmeq_start(&n->q, &n->env)) == -EAGAIN && mono_ns() < end; ) cpu_relax();
	for (end = mono_ns() + patience; !r && (r = nvmeq_ready(&n->q)) == 0 && mono_ns() < end; ) cpu_relax();
	if (r == 1) return 0;
	kprintf(KERN_ERR "nvme%d: does not start (%d)\n", n->nr, r);
	return -EIO;
}

/* Its memory comes back once the controller says that it is off */
static void nvme_let_go(nvme_t *n)
{
	uint64_t end = mono_ns() + 5000000000ULL;
	n->dead = 1;
	while (nvmeq_off(&n->env) != 0)
		if (mono_ns() > end) return;
	buddy_free(n->env.pool_bus, NVMEQ_POOL_ORDER);
	buddy_free(n->env.mem_bus, NVMEQ_MEM_ORDER);
	n->pool = n->env.mem = NULL;
}

int nvme_pci_disk(const block_device_t *dev, nvme_disk_t *out)
{
	if (dev->read != nvme_read) return -1;
	const nvme_ns_t *ns = dev->priv;
	const nvme_t *n = ns->ctrl;
	if (n->disks != 1) return -1;
	*out = (nvme_disk_t){ n->where, ns->nsid, ns->lba_shift, n->max_bytes, n->regs_phys, n->env.reg[DISK_REG_COMMON] };
	return 0;
}

void nvme_pci_release(block_device_t *dev) { nvme_let_go(((nvme_ns_t *)dev->priv)->ctrl); }

#define NVME_NS_LOOK 256     /* namespace ids tried: NN may say thousands, all but a few inactive */

static int nvme_probe(const pci_fn_t *f)
{
	static int nctrl;                       /* probing is one at a time, at boot */
	uint16_t cmd = pci_read16(f->bus, f->dev, f->fn, PCI_COMMAND);
	pci_write16(f->bus, f->dev, f->fn, PCI_COMMAND, cmd | PCI_CMD_MEM);

	uint64_t bar = pci_read32(f->bus, f->dev, f->fn, PCI_BAR0) & ~0xFUL;
	bar |= (uint64_t)pci_read32(f->bus, f->dev, f->fn, PCI_BAR1) << 32;
	nvme_t *n = bar ? kmalloc(sizeof(*n)) : NULL;
	if (!n) return -1;
	memset(n, 0, sizeof(*n));
	n->lock = (mutex_t)MUTEX_INIT;
	n->nr = nctrl++;                        /* a controller that fails keeps its number, as on Linux */
	n->where = f->bus << 8 | f->dev << 3 | f->fn;
	n->regs_phys = bar;
	n->env.reg[DISK_REG_COMMON] = ioremap(bar, NVMEQ_REGS_LEN, VM_READ | VM_WRITE | VM_NOCACHE | VM_DEVICE);
	n->env.reg_len[DISK_REG_COMMON] = NVMEQ_REGS_LEN;
	if (!n->env.reg[DISK_REG_COMMON] || nvme_start(n) != 0) return -1;
	uint8_t *id = n->pool;                  /* what IDENTIFY says is read before the first request */
	for (int i = 0; i < 8; i++) {
		if (live[i]) continue;
		live[i] = n;
		if (i == 0) kexec_quiesce_register(nvme_quiesce);
		break;
	}
	if (nvme_identify(n, 1, 0) != 0) { kprintf(KERN_ERR "nvme%d: identify ctrl failed\n", n->nr); return -1; }
	char serial[48];
	memset(serial, 0, sizeof(serial));
	block_copy_serial(serial, sizeof(serial), (const char *)id + 4, 20);
	int cache = id[525] & 1 ? BLOCK_CACHE_BACK : BLOCK_CACHE_THROUGH;   /* VWC: a volatile write cache */
	uint32_t nn = *(uint32_t *)(id + 516);                              /* NN: the highest namespace id */
	nvme_rest_find(n, id);
	if (id[77] && id[77] < NVMEQ_POOL_ORDER) n->max_bytes = 4096u << id[77];   /* MDTS */
	for (uint32_t i = 1; i <= nn && i <= NVME_NS_LOOK && !n->dead; i++) {
		memset(id, 0, 4096);
		if (nvme_identify(n, 0, i) == 0) nvme_add_ns(n, i, id, serial, cache, f);
	}
	if (!n->disks) kprintf(KERN_WARN "nvme%d: no usable namespace\n", n->nr);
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
