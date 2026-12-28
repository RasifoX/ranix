/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── disk drivers that run on either side of the wall ────────────────────────
 * The kernel's half of a driver written to drivers/block/disk.h: the request
 * under way, the memory its data goes through, the block device in front and the
 * PCI function behind. The driver is a domain (kernel/domain.c), outside the
 * kernel or in it; the task that wants something of the disk runs it. The block
 * device is the one the system knew before: mounts and open files do not notice
 * when its driver moves, breaks or starts again.
 *
 * The block layer has one request at a time for a disk, under the device's lock,
 * and the task that holds the lock is the only one that answers for it. When the
 * driver ends meanwhile, however that came, what became of the request at the
 * device is not known, and it is asked for again:
 * - Once answered, never twice: only an answer to the last number asked counts,
 *   and a new driver starts with the device reset and knowing no number.
 * - A read asked for again changes nothing. A write puts the same bytes to the
 *   same place; nobody was told it was done, and nothing that came after it was
 *   given out, so nothing newer can be there.
 * - No request passes a flush, asked again or not: each one leaves when the one
 *   before it was answered. What was written before the end sits in the device's
 *   cache, which a reset does not empty, and the flush asked again covers it.
 * The device is given the kernel's own copy of the data and never the caller's
 * memory. A new driver runs only after the device was kept from memory and reset
 * (disk_quiet), and the copy is filled for another request only after that.
 *
 * The root file system may be on this disk: the way back from an end takes no
 * memory and touches no file (domain_prepare), or it could wait for itself.
 * ───────────────────────────────────────────────────────────────────────── */
#include <kernel/block.h>
#include <kernel/domain.h>
#include <kernel/errno.h>
#include <kernel/init.h>
#include <kernel/kprintf.h>
#include <kernel/lib/string.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/mmu.h>
#include <kernel/mm/vm.h>
#include <kernel/pci.h>
#include <kernel/proc.h>
#include <kernel/time.h>
#include <drivers/block/nvme.h>
#include <drivers/block/nvmeq.h>
#include <drivers/block/vblk.h>
#include <drivers/block/virtio_blk.h>
#include <drivers/virtio/virtio_pci.h>

#define GIVE_UP_NS   120000000000ULL  /* what one try gets at last: a flush may push a host's whole page cache to a slow disk */
#define SILENT_NS    100000000ULL     /* no answer for this long, or for 8 times the slowest one lately: the driver is */
#define SLOW_NS      2000000000ULL    /* started again. This long for a flush, and for a disk that was given up */
enum { AGAIN = 1, SILENT, STALE };    /* what became of the request is not known: no driver, no answer, not asked there */

typedef struct {
	int      op, r, state;
	uint64_t lba;                     /* of the disk's own blocks, all of them in bytes */
	uint32_t bytes;
	uint8_t *buf;                     /* the caller's, for the len bytes from skip on */
	uint32_t skip, len;
} job_t;
enum { JOB_WAITS = 0, JOB_DONE };

struct disk;
/* A family of disks: whose driver boots them, and which one can move */
typedef struct {
	const char    *image;             /* the driver, domain/NAME.c */
	disk_driver_t *run;               /* the same in the kernel */
	uint64_t       spin_ns;           /* an answer mostly comes within this, and is looked for without a sleep */
	int            pool_order;        /* pages for a request's data, within what a device takes in one piece */
	int            mem_order;         /* and for the device's rings */
	/* the PCI function of a disk the family's boot driver has, bus << 8 | dev << 3 | fn, or -1 */
	int          (*where)(const block_device_t *dev);
	int          (*registers)(struct disk *k);      /* env.reg, reg_at and what is particular in ask: 0 or -errno */
	void         (*release)(block_device_t *dev);   /* by the boot driver, under the device's lock */
} disk_kind_t;

typedef struct disk {
	const disk_kind_t *kind;
	block_device_t *dev;
	domain_t       *d;                /* the driver: where it runs, and whether it does */
	disk_env_t      env;              /* placed in the kernel: what it was given, and its state */
	union { vblk_t vblk; nvmeq_t nvme; } drv;
	uint64_t        reg_at[DISK_REGS];
	disk_ask_t     *ask;
	uint8_t        *pool;
	uint32_t        seq;              /* under the device's lock, like all that is about the request */
	volatile int    up;               /* an instance runs, as far as is known */
	int             given_up;         /* no driver got an answer: requests are refused, but one now and then */
	uint64_t        probe_ns;         /* from when on the next of those is let through */
	uint64_t        slowest;          /* answer lately */
	uint64_t        asked_ns;         /* when the request under way was last asked for */
	/* only shown (/proc/domains): requests answered, how often the device was given one, how many the
	 * thread did, and the longest that one took which had to be asked for again */
	uint64_t        answered, given, by_thread, longest_ns;
	spinlock_t      lock;             /* of job, and of who sleeps for up */
	wait_queue_t    wait;
	job_t          *job;              /* for the disk's thread, from a task too deep in its stack to run the driver */
	uint8_t         bus, devn, fn;
} disk_t;

/* ── the driver's surroundings ────────────────────────────── */

static long disk_dma_on(void *cookie)
{
	disk_t *k = cookie;
	pci_write16(k->bus, k->devn, k->fn, PCI_COMMAND,
	            (uint16_t)(pci_read16(k->bus, k->devn, k->fn, PCI_COMMAND) | PCI_CMD_MASTER));
	k->ask->seq = 0;                      /* whoever filled the pool before this fills it again: something may have landed there */
	return 0;
}

/* Before a driver starts, wherever it runs and whatever ended the one before */
static void disk_quiet(void *priv)
{
	disk_t *k = priv;
	k->up = 0;
	pci_write16(k->bus, k->devn, k->fn, PCI_COMMAND,
	            (uint16_t)(pci_read16(k->bus, k->devn, k->fn, PCI_COMMAND) & ~PCI_CMD_MASTER));
	(void)pci_read16(k->bus, k->devn, k->fn, PCI_COMMAND);   /* the write has arrived */
}

static void disk_up(void *priv)
{
	disk_t *k = priv;
	uint64_t f = spin_lock_irq(&k->lock);
	k->up = 1;
	spin_unlock_irq(&k->lock, f);
	wake_up(&k->wait);
}

/* The driver as the kernel has it built in: the operations of domain/virtio_blk.c or nvme.c */
static long disk_inside(void *priv, uint32_t op, uint64_t arg)
{
	disk_t *k = priv;
	return k->kind->run(&k->drv, &k->env, op, arg);
}

static void disk_show(void *priv, kout_t *o)
{
	const disk_t *k = priv;
	kout_s(o, "  requests=");    kout_u(o, k->answered);
	kout_s(o, " again=");        kout_u(o, k->given > k->answered ? k->given - k->answered : 0);
	kout_s(o, " by_thread=");    kout_u(o, k->by_thread);
	kout_s(o, " longest_us=");   kout_u(o, k->longest_ns / 1000);
	kout_c(o, '\n');
}

static const domain_ops_t disk_ops = {
	.quiet = disk_quiet, .dma_on = disk_dma_on, .up = disk_up, .inside = disk_inside, .show = disk_show,
};

/* ── a request ────────────────────────────────────────────── */

typedef struct { disk_t *k; int r; int64_t answer; } look_t;

/* Has it been answered, or is there nobody to answer it? For block_wait. */
static int disk_look(void *arg)
{
	look_t *l = arg;
	l->r = domain_call(l->k->d, DISK_OP_LOOK, l->k->seq, &l->answer);
	if (l->r == -EBUSY) return 0;         /* only a test is ever in there beside us */
	return l->r || l->answer;
}

/* Until an instance runs, or for a moment: the caller counts the time */
static void disk_wait_up(disk_t *k)
{
	uint64_t f = spin_lock_irq(&k->lock);
	if (k->up) spin_unlock_irq(&k->lock, f);
	else sleep_on_locked_until_ns(&k->wait, &k->lock, f, mono_ns() + 10000000ULL);
}

/* The driver is of no use, and the device may still be at the request */
static void disk_refuse(disk_t *k, const char *why)
{
	k->up = 0;
	domain_reject(k->d, why);
}

/* Ask once. 0 or -EIO: the device's answer; AGAIN, SILENT, STALE; -EDEADLK: not from here. */
static int disk_once(disk_t *k, const job_t *j, uint64_t patience)
{
	disk_wait_up(k);
	if (!k->up) return AGAIN;
	if (!++k->seq) k->seq = 1;
	k->ask->op = (uint32_t)j->op;
	k->ask->sector = j->lba;
	k->ask->bytes = j->bytes;
	__atomic_store_n(&k->ask->seq, k->seq, __ATOMIC_SEQ_CST);   /* before the pool is filled: see disk_dma_on */
	if (j->op == DISK_WRITE) memcpy(k->pool, j->buf, j->len);
	look_t l = { .k = k };
	uint64_t t0 = k->asked_ns = mono_ns();
	while ((l.r = domain_call(k->d, DISK_OP_ASK, k->seq, &l.answer)) == -EBUSY) cpu_relax();
	int first = l.r;
	if (!l.r && !l.answer && block_wait_spin(disk_look, &l, patience, k->kind->spin_ns) != 0) {
		k->given++;
		disk_refuse(k, "no answer");
		return SILENT;
	}
	if (l.r == -EDEADLK) return l.r;
	k->given += first != -ENODEV;
	if (l.r == -ENODEV) task_sleep_until_ns(mono_ns() + 50000);   /* between its end and disk_quiet */
	if (l.r) return AGAIN;
	if (l.answer == -ESTALE) return STALE;
	if (l.answer != 1 && l.answer != -EIO) { disk_refuse(k, "answer"); return AGAIN; }
	k->given_up = 0;
	domain_worked(k->d);
	k->answered++;
	uint64_t took = mono_ns() - t0;
	k->slowest = took > k->slowest ? took : k->slowest - (k->slowest - took) / 64;
	if (l.answer == 1 && j->op == DISK_READ) memcpy(j->buf, k->pool + j->skip, j->len);
	return l.answer == 1 ? 0 : -EIO;
}

/* Ask until it is answered or no driver gets an answer. A disk that is only slow
 * must be given its time: after a silence the next try gets four times what that
 * one took, the reset with it, and the last one as long as a driver that never
 * was started again would have waited. */
static int disk_try(disk_t *k, const job_t *j)
{
	uint64_t t0 = mono_ns(), now;
	uint64_t patience = k->slowest * 8, least = j->op == DISK_FLUSH || k->given_up ? SLOW_NS : SILENT_NS;
	if (patience < least) patience = least;
	uint64_t most = GIVE_UP_NS / 2;     /* the last try is a new driver's, however slow the disk was */
	for (int was = 0, r; ; was = r) {
		if (patience > most) patience = most;
		r = disk_once(k, j, patience);
		if (r <= 0) return r;
		now = mono_ns();
		if (r == SILENT) {
			if (patience == GIVE_UP_NS || k->given_up) return AGAIN;
			while (!k->up && mono_ns() - now < GIVE_UP_NS) disk_wait_up(k);
			patience = (mono_ns() - k->asked_ns) * 4;
			most = GIVE_UP_NS;
			t0 = mono_ns();             /* what follows counts from here: it was the disk's time */
		} else if (now - t0 > (k->given_up ? SLOW_NS : GIVE_UP_NS)) {
			return AGAIN;
		}
		/* right once, when a driver came in between; again, and it is no answer */
		if (r == STALE && was == STALE) disk_refuse(k, "stale");
	}
}

/* Up to what the pool holds. Under the device's lock. A disk that was given up costs those
 * who come after no such wait: they are refused at once, but for one now and then
 * that finds out whether it answers again. */
static int disk_do(disk_t *k, const job_t *j)
{
	uint64_t t0 = mono_ns(), before = k->given;
	if (k->given_up && (!k->up || t0 < k->probe_ns)) return -EIO;
	int r = disk_try(k, j);
	if (r == -EDEADLK) return r;
	uint64_t took = mono_ns() - t0;
	if (k->given - before > 1 && took > k->longest_ns) k->longest_ns = took;
	if (r == AGAIN) {
		if (!k->given_up) kprintf(KERN_ERR "%s: no driver gets an answer, disk given up until one does\n", k->dev->name);
		k->given_up = 1;
		k->probe_ns = mono_ns() + (took < GIVE_UP_NS / 8 ? took * 8 : GIVE_UP_NS);
		disk_refuse(k, "no driver gets an answer");
	}
	if (r)
		kprintf(KERN_ERR "%s: %s of block %lu failed\n", k->dev->name,
		        j->op == DISK_FLUSH ? "flush" : j->op == DISK_WRITE ? "write" : "read", (unsigned long)j->lba);
	return r ? -EIO : 0;
}

/* The same by the disk's thread */
static int disk_hand_over(disk_t *k, job_t *j)
{
	uint64_t f = spin_lock_irq(&k->lock);
	j->state = JOB_WAITS;
	k->job = j;
	spin_unlock_irq(&k->lock, f);
	wake_up(&k->wait);
	for (;;) {
		f = spin_lock_irq(&k->lock);
		if (j->state == JOB_DONE) break;
		sleep_on_locked(&k->wait, &k->lock, f);
	}
	spin_unlock_irq(&k->lock, f);
	return j->r;
}

static disk_t *volatile thread_for;      /* the disk a new thread is for: proc_create passes nothing on */

static void disk_thread(void)
{
	disk_t *k = thread_for;
	__atomic_store_n(&thread_for, NULL, __ATOMIC_RELEASE);
	for (;;) {
		uint64_t f = spin_lock_irq(&k->lock);
		job_t *j = k->job;
		if (!j) { sleep_on_locked(&k->wait, &k->lock, f); continue; }
		k->job = NULL;
		spin_unlock_irq(&k->lock, f);
		j->r = disk_do(k, j);
		k->by_thread++;
		f = spin_lock_irq(&k->lock);
		j->state = JOB_DONE;
		spin_unlock_irq(&k->lock, f);
		wake_up(&k->wait);
	}
}

static int disk_run(block_device_t *dev, int op, uint64_t lba, uint8_t *buf, uint64_t count)
{
	disk_t *k = dev->priv;
	do {
		uint32_t skip = 0, n = 0, bytes = count ? disk_piece(lba, count, k->ask->shift, k->env.pool_len, &skip, &n) : 0;
		if (op == DISK_WRITE && bytes != n * BLOCK_SIZE) return -EINVAL;     /* a part of one of the disk's blocks */
		job_t j = { .op = op, .lba = lba - skip, .bytes = bytes, .buf = buf, .skip = skip * BLOCK_SIZE, .len = n * BLOCK_SIZE };
		int r = domain_enterable() ? disk_do(k, &j) : -EDEADLK;
		if (r == -EDEADLK) r = disk_hand_over(k, &j);
		if (r) return r;
		lba += n;
		buf += (size_t)n * BLOCK_SIZE;
		count -= n;
	} while (count);
	return 0;
}

static int disk_read(block_device_t *dev, uint64_t lba, void *buf, uint64_t count)
{
	return count ? disk_run(dev, DISK_READ, lba, buf, count) : 0;
}

static int disk_write(block_device_t *dev, uint64_t lba, const void *buf, uint64_t count)
{
	return count ? disk_run(dev, DISK_WRITE, lba, (uint8_t *)buf, count) : 0;
}

static int disk_flush(block_device_t *dev) { return disk_run(dev, DISK_FLUSH, 0, NULL, 0); }

/* ── moving ───────────────────────────────────────────────── */

/* One whose driver never started */
static void disk_free(disk_t *k)
{
	if (!k) return;
	domain_free(k->d);
	if (k->ask) buddy_free(VIRT_TO_PHYS(k->ask), 0);
	if (k->env.mem) buddy_free(k->env.mem_bus, k->kind->mem_order);
	if (k->pool) buddy_free(k->env.pool_bus, k->kind->pool_order);
	kfree(k);
}

static void *disk_pages(int order)
{
	void *pa = buddy_alloc(order);
	return pa ? memset((void *)PHYS_TO_VIRT(pa), 0, (size_t)PAGE_SIZE << order) : NULL;
}

/* Virtio's by the modern interface */
static int virtio_registers(disk_t *k)
{
	virtio_pci_t vp;
	memset(&vp, 0, sizeof vp);
	vp.bus = k->bus;
	vp.dev = k->devn;
	vp.fn = k->fn;
	if (virtio_pci_open(&vp) != 0) return -ENODEV;
	const uint64_t at[DISK_REGS] = { vp.common_phys, vp.notify_phys, vp.device_phys };
	const uint32_t len[DISK_REGS] = { vp.common_len, vp.notify_len, vp.device_len };
	volatile uint8_t *const va[DISK_REGS] = { vp.common, vp.notify, vp.device };
	for (int i = 0; i < DISK_REGS; i++) { k->reg_at[i] = at[i]; k->env.reg[i] = va[i]; k->env.reg_len[i] = len[i]; }
	k->env.notify_mul = vp.notify_mul;
	k->ask->shift = 9;
	return 0;
}

#if IS_ENABLED(CONFIG_BLK_DEV_NVME)
static int nvme_where(const block_device_t *dev)
{
	nvme_disk_t n;
	return nvme_pci_disk(dev, &n) == 0 ? n.where : -1;
}

static int nvme_registers(disk_t *k)
{
	nvme_disk_t n;
	if (nvme_pci_disk(k->dev, &n) != 0) return -ENODEV;
	k->reg_at[DISK_REG_COMMON] = n.regs_phys;
	k->env.reg[DISK_REG_COMMON] = n.regs;
	k->env.reg_len[DISK_REG_COMMON] = NVMEQ_REGS_LEN;
	if (n.max_bytes < k->env.pool_len) k->env.pool_len = n.max_bytes;
	k->ask->unit = n.unit;
	k->ask->shift = n.shift;
	return 0;
}
#endif

/* The device's registers found, and all it needs granted. 0 or -errno. */
static int disk_grants(disk_t *k)
{
	disk_env_t *e = &k->env;
	uint64_t tp = 0;
	uint32_t tl = 0;
	int r = k->kind->registers(k);
	if (r) return r;
	k->ask->notify_mul = e->notify_mul;
	k->ask->pool_bus = e->pool_bus;
	k->ask->pool_len = e->pool_len;
	if (pci_msix_table(k->bus, k->devn, k->fn, &tp, &tl) != 0) tl = 0;   /* it has none */
	r = domain_grant(k->d, DOM_GRANT_SHARED | DOM_GRANT_RO, DISK_TAG_ASK, VIRT_TO_PHYS(k->ask), PAGE_SIZE);
	if (!r) r = domain_grant(k->d, DOM_GRANT_DMA, DISK_TAG_MEM, e->mem_bus, e->mem_len);
	for (uint32_t i = 0; i < DISK_REGS && !r; i++) {
		uint64_t at = k->reg_at[i];
		if (!e->reg_len[i]) continue;
		/* the page with the interrupt table is not given away */
		if (tl && (at & PAGE_MASK) < tp + tl && (tp & PAGE_MASK) < at + e->reg_len[i]) return -EPERM;
		r = domain_grant(k->d, DOM_GRANT_MMIO, DISK_TAG_REG + i, at, e->reg_len[i]);
	}
	return r;
}

static const disk_kind_t kinds[] = {
	{ "virtio_blk", vblk_run, 20000, 4, 0, virtio_blk_pci_where, virtio_registers, virtio_blk_pci_release },
#if IS_ENABLED(CONFIG_BLK_DEV_NVME)
	{ "nvme", nvmeq_run, NVMEQ_SPIN_NS, NVMEQ_POOL_ORDER, NVMEQ_MEM_ORDER, nvme_where, nvme_registers, nvme_pci_release },
#endif
};

static const disk_kind_t *disk_kind(const block_device_t *dev)
{
	for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++)
		if (kinds[i].where(dev) >= 0) return &kinds[i];
	return NULL;
}

/* All a movable driver for dev needs, dev untouched. NULL: it cannot be had. */
static disk_t *disk_new(block_device_t *dev, const disk_kind_t *kind, int out)
{
	int where = kind->where(dev);
	disk_t *k = kmalloc(sizeof *k);
	if (!k) return NULL;
	memset(k, 0, sizeof *k);
	k->dev = dev;
	k->kind = kind;
	k->bus = (uint8_t)(where >> 8);
	k->devn = (uint8_t)(where >> 3) & 31;
	k->fn = (uint8_t)where & 7;
	k->lock = (spinlock_t)SPINLOCK_INIT;
	wait_queue_init(&k->wait);
	k->ask = disk_pages(0);
	k->pool = disk_pages(kind->pool_order);
	k->env.mem = disk_pages(kind->mem_order);
	k->d = domain_new(dev->name, kind->image);
	if (!k->ask || !k->pool || !k->env.mem || !k->d) { disk_free(k); return NULL; }
	k->env.ask = k->ask;
	k->env.pool_bus = VIRT_TO_PHYS(k->pool);
	k->env.pool_len = (uint32_t)PAGE_SIZE << kind->pool_order;
	k->env.mem_bus = VIRT_TO_PHYS(k->env.mem);
	k->env.mem_len = (uint32_t)PAGE_SIZE << kind->mem_order;
	k->env.dma_on = disk_dma_on;
	k->env.cookie = k;
	domain_set_ops(k->d, &disk_ops, k);
	domain_place(k->d, 1);
	if (disk_grants(k) == 0 && (!out || domain_prepare(k->d) == 0)) {
		thread_for = k;
		if (proc_create("diskd", disk_thread) > 0) {
			while (__atomic_load_n(&thread_for, __ATOMIC_ACQUIRE)) task_sleep_until(kernel_ticks + 1);
			return k;
		}
		thread_for = NULL;
	}
	disk_free(k);
	return NULL;
}

/* dev from the driver it has to this one, which is not started: requests wait */
static void disk_take(disk_t *k)
{
	block_device_t *dev = k->dev;
	mutex_lock(&dev->lock);               /* nothing is under way */
	k->kind->release(dev);
	dev->priv = k;
	dev->read = disk_read;
	if (dev->drv_write) dev->drv_write = disk_write;
	if (dev->flush) dev->flush = disk_flush;
	mutex_unlock(&dev->lock);
}

/* A disk's driver to the other side of the wall; requests wait meanwhile. The
 * memory for it is there before the old driver stops. */
static int disk_move(const char *name, int out)
{
	static mutex_t moving = MUTEX_INIT;
	block_device_t *dev = block_device_find(name);
	if (!dev || dev->parent) return -ENODEV;
	mutex_lock(&moving);
	disk_t *k = dev->read == disk_read ? dev->priv : NULL, *fresh = NULL;
	int was = k ? domain_inside(k->d) : 1, r = 0;
	uint64_t t0 = 0;
	if (k && was == !out) goto done;
	if (!k) {
		const disk_kind_t *kind = disk_kind(dev);
		r = kind && (k = fresh = disk_new(dev, kind, out)) ? 0 : -EOPNOTSUPP;
	}
	else if (out) r = domain_prepare(k->d);
	if (r) goto done;
	t0 = mono_ns();
	if (fresh) disk_take(k);
	else domain_stop(k->d);
	domain_place(k->d, !out);
	r = domain_start(k->d);
	if (r && was != !out) {               /* not there: back to where it was, and there it is tried until it runs */
		domain_stop(k->d);
		domain_place(k->d, was);
		domain_start(k->d);
	}
	t0 = mono_ns() - t0;
done:
	mutex_unlock(&moving);
	const char *to = out ? "outside the kernel" : "in the kernel";
	if (r && r != -EOPNOTSUPP) kprintf(KERN_ERR "%s: driver does not run %s (%d)\n", name, to, r);
	else if (!r && t0) kprintf(KERN_INFO "%s: driver runs %s, moved in %lu us\n", name, to, (unsigned long)(t0 / 1000));
	return r;
}

void disk_movable_init(void) { domains_add_mover(disk_move); }
