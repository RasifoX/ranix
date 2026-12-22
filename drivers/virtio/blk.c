/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Virtio disks (virtio 1.2, 5.2): vda, vdb, ... The block layer has one request
 * on its way at a time. The device works on the caller's buffer itself, page by
 * page; its interrupt ends the wait. */
#include <drivers/virtio/virtio.h>
#include <kernel/block.h>
#include <kernel/errno.h>
#include <kernel/hal.h>
#include <kernel/kprintf.h>
#include <kernel/proc.h>
#include <kernel/sched.h>
#include <kernel/lib/rootspec.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/vm.h>
#include <kernel/mm/pmm.h>
#include <asm/mmu.h>

#define F_SIZE_MAX  (1ULL << 1)
#define F_SEG_MAX   (1ULL << 2)
#define F_RO        (1ULL << 5)
#define F_BLK_SIZE  (1ULL << 6)
#define F_FLUSH     (1ULL << 9)      /* it has a cache, which a flush request empties */

enum { T_IN = 0, T_OUT = 1, T_FLUSH = 4, T_GET_ID = 8 };
enum { C_CAPACITY = 0, C_SIZE_MAX = 8, C_SEG_MAX = 12, C_BLK_SIZE = 20 };   /* configuration */

#define PIECES     128               /* of a request's data: half a megabyte in pages */
#define TIMEOUT_NS 30000000000ULL
#define ID_BYTES   20

typedef struct {
	virtio_dev_t  *dev;
	vqueue_t       q;
	block_device_t disk;
	struct { uint32_t type, prio; uint64_t sector; } head;     /* the device reads it */
	volatile uint8_t status;                                   /* and writes this */
	uint32_t       pieces, piece_max;                          /* what one request may carry */
	vq_piece_t     piece[PIECES + 2];
	process_t *volatile waiter;
	char           id[ID_BYTES];
} vblk_t;

static uint64_t pa_of(const void *p)
{
	uint64_t va = (uint64_t)p, pa = arch_vm_get_paddr(kernel_vm_space->root, va & ~(uint64_t)(PAGE_SIZE - 1));
	return pa ? pa | (va & (PAGE_SIZE - 1)) : 0;
}

/* pieces for as much of buf as one request takes, from slot 1 on: their number, and the bytes in *len */
static int map_buffer(vblk_t *b, uint8_t *buf, uint64_t *len)
{
	uint64_t done = 0;
	int n = 0;
	while (done < *len) {
		uint64_t pa = pa_of(buf + done), left = *len - done;
		uint32_t part = PAGE_SIZE - (uint32_t)(pa & (PAGE_SIZE - 1));
		if (!pa) break;
		if (part > left) part = (uint32_t)left;
		vq_piece_t *last = &b->piece[n];     /* slot 0 is the head: n of ours so far end here */
		if (n && last->pa + last->len == pa && last->len + part <= b->piece_max) last->len += part;
		else if (n == (int)b->pieces) break;
		else b->piece[++n] = (vq_piece_t){ pa, part };
		done += part;
	}
	/* a whole number of sectors: a piece cut inside one gives the rest back */
	for (uint64_t over = done % BLOCK_SIZE; over && n; ) {
		vq_piece_t *last = &b->piece[n];
		uint32_t cut = over < last->len ? (uint32_t)over : last->len;
		last->len -= cut; over -= cut; done -= cut;
		if (!last->len) n--;
	}
	*len = done;
	return n;
}

static int finished(void *arg) { return vq_done(&((vblk_t *)arg)->q); }

static void vblk_irq(virtio_dev_t *d)
{
	vblk_t *b = d->priv;
	process_t *p = b->waiter;
	if (p) task_wake(p);
}

static int vblk_begin(vblk_t *b)
{
	if (virtio_start(b->dev, F_SIZE_MAX | F_SEG_MAX | F_RO | F_BLK_SIZE | F_FLUSH | VIRTIO_F_EVENT_IDX)) return -1;
	vq_free(&b->q);
	if (vq_init(b->dev, &b->q, 0, 256)) return -1;
	virtio_ready(b->dev);
	return 0;
}

/* One request with n data pieces. After a timeout the device is started anew:
 * until then it may still write into the caller's memory. */
static int request(vblk_t *b, uint32_t type, uint64_t sector, int n, int to_device)
{
	b->head.type   = type;
	b->head.prio   = 0;
	b->head.sector = sector;
	b->status      = 0xFF;
	b->piece[0]     = (vq_piece_t){ pa_of(&b->head), sizeof b->head };
	b->piece[n + 1] = (vq_piece_t){ pa_of((const void *)&b->status), 1 };
	b->waiter = task_current();
	int out = 1 + (to_device ? n : 0);
	if (vq_add(&b->q, b->piece, out, n + 2 - out, b) == 0) vq_kick(&b->q);
	int late = block_wait(finished, b, TIMEOUT_NS);
	b->waiter = NULL;
	if (late) {
		vblk_begin(b);
		return -ETIMEDOUT;
	}
	vq_take(&b->q, NULL);
	return b->status == 0 ? 0 : -EIO;
}

static int transfer(vblk_t *b, uint32_t type, uint64_t lba, uint8_t *buf, uint64_t count)
{
	for (uint64_t left = count * BLOCK_SIZE, len; left; left -= len, buf += len, lba += len / BLOCK_SIZE) {
		len = left;
		int n = map_buffer(b, buf, &len);
		int r = n ? request(b, type, lba, n, type == T_OUT) : -EFAULT;
		if (r) {
			if (r != -ETIMEDOUT)
				kprintf(KERN_ERR "%s: %s of block %llu failed\n", b->disk.name, type == T_OUT ? "write" : "read", lba);
			return r;
		}
	}
	return 0;
}

static int vblk_read(block_device_t *d, uint64_t lba, void *buf, uint64_t count)
{
	return transfer(d->priv, T_IN, lba, buf, count);
}

static int vblk_write(block_device_t *d, uint64_t lba, const void *buf, uint64_t count)
{
	return transfer(d->priv, T_OUT, lba, (uint8_t *)buf, count);
}

static int vblk_flush(block_device_t *d) { return request(d->priv, T_FLUSH, 0, 0, 0); }

static uint32_t limit(uint64_t v, uint32_t max) { return v && v < max ? (uint32_t)v : max; }

int virtio_blk_attach(virtio_dev_t *d)
{
	vblk_t *b = kmalloc(sizeof *b);
	if (!b) return -1;
	memset(b, 0, sizeof *b);
	b->dev = d;
	d->priv = b;
	if (vblk_begin(b)) { kfree(b); return -1; }
	b->pieces    = limit(d->features & F_SEG_MAX ? virtio_config(d, C_SEG_MAX, 4) : 0, PIECES);
	b->piece_max = limit(d->features & F_SIZE_MAX ? virtio_config(d, C_SIZE_MAX, 4) : 0, 1u << 30);
	if (b->q.size < b->pieces + 2) b->pieces = b->q.size - 2u;
	d->on_queue = vblk_irq;
	virtio_irq_on(d, "virtio-blk");
	static int count;            /* devices are probed one at a time, at boot */
	block_device_t *k = &b->disk;
	rootspec_linux_disk("vblk0", count++, k->name, sizeof k->name);
	k->size_blocks = virtio_config(d, C_CAPACITY, 8);
	k->lba_size    = d->features & F_BLK_SIZE ? (uint32_t)virtio_config(d, C_BLK_SIZE, 4) : 0;
	k->read        = vblk_read;
	k->write       = d->features & F_RO ? NULL : vblk_write;
	k->flush       = d->features & F_FLUSH ? vblk_flush : NULL;
	k->cache       = d->features & F_FLUSH ? BLOCK_CACHE_BACK : BLOCK_CACHE_THROUGH;
	k->priv        = b;
	k->sysfs_pci   = d->sysfs_pci;
	b->piece[1] = (vq_piece_t){ pa_of(b->id), sizeof b->id };
	if (request(b, T_GET_ID, 0, 1, 0) == 0) block_copy_serial(k->serial, sizeof k->serial, b->id, sizeof b->id);
	kprintf(KERN_INFO "%s: virtio disk, %llu MB%s%s\n", k->name, k->size_blocks >> 11,
	        k->write ? "" : ", read-only", k->flush ? ", with a cache" : "");
	return block_device_register(k) == 0 ? 0 : -1;
}
