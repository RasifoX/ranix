/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Split virtqueues (virtio 1.2, 2.7) and the steps every device's start has in
 * common (3.1.1). The three parts of a queue are laid out one after another
 * with the used ring on a page of its own, the one order devices of before 1.0
 * take. What a device writes back is checked before it is believed. */
#include <drivers/irqchip/irqchip.h>
#include <drivers/virtio/virtio.h>
#include <kernel/hal.h>
#include <kernel/irq.h>
#include <kernel/kprintf.h>
#include <kernel/lib/fwcheck.h>
#include <kernel/lib/string.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/pmm.h>
#include <asm/mmu.h>

struct vq_desc { uint64_t addr; uint32_t len; uint16_t flags, next; };
struct vq_slot {
	void    *cookie;           /* a chain's first descriptor: whose it is, NULL when not in use */
	uint16_t next, last, n;    /* the next one; of a chain's first also its last and its length */
};

#define DESC_NEXT          1
#define DESC_WRITE         2       /* the device writes this piece */
#define AVAIL_NO_INTERRUPT 1
#define USED_NO_NOTIFY     1

/* ── devices ────────────────────────────────────────────────────────────── */

int virtio_probe(const virtio_dev_t *found)
{
	virtio_dev_t *d = kmalloc(sizeof *d);
	if (!d) return -1;
	*d = *found;
	int r = -1;
	switch (d->type) {
	case VIRTIO_ID_NET:   r = virtio_net_attach(d); break;
	case VIRTIO_ID_BLOCK: r = virtio_blk_attach(d); break;
	default: break;                     /* no driver for it here */
	}
	if (r) kfree(d);
	return r;
}

static void virtio_irq(void *dev)
{
	virtio_dev_t *d = dev;
	uint32_t why = d->ops->isr(d);
	if ((why & VIRTIO_ISR_QUEUE) && d->on_queue) d->on_queue(d);
	if ((why & VIRTIO_ISR_CONFIG) && d->on_config) d->on_config(d);
}

void virtio_irq_on(virtio_dev_t *d, const char *name)
{
	if (!d->irq) return;
	d->line = (irq_action_t){ .fn = virtio_irq, .arg = d, .name = name };
	irq_register_shared(d->irq, &d->line);
	irqchip_enable_irq(d->irq);
}

int virtio_start(virtio_dev_t *d, uint64_t want)
{
	d->ops->set_status(d, 0);
	for (int i = 0; d->ops->status(d) && i < 1000000; i++) cpu_relax();
	if (d->ops->status(d)) return -1;
	d->ops->set_status(d, VIRTIO_S_ACK);
	d->ops->set_status(d, VIRTIO_S_ACK | VIRTIO_S_DRIVER);
	d->features = d->ops->features(d) & (want | VIRTIO_F_VERSION_1);
	d->ops->set_features(d, d->features);
	if (d->features & VIRTIO_F_VERSION_1) {
		d->ops->set_status(d, VIRTIO_S_ACK | VIRTIO_S_DRIVER | VIRTIO_S_FEATURES_OK);
		if (!(d->ops->status(d) & VIRTIO_S_FEATURES_OK)) { virtio_failed(d); return -1; }
	}
	return 0;
}

void virtio_ready(virtio_dev_t *d)
{
	d->ops->set_status(d, (uint8_t)(d->ops->status(d) | VIRTIO_S_DRIVER_OK));
}

void virtio_failed(virtio_dev_t *d)
{
	d->ops->set_status(d, (uint8_t)(d->ops->status(d) | VIRTIO_S_FAILED));
}

uint64_t virtio_config(virtio_dev_t *d, unsigned off, unsigned len)
{
	union { uint64_t whole; uint8_t b[8]; } u = { 0 };
	uint64_t v = 0;
	d->ops->config(d, off, u.b, len);
	for (int i = 7; i >= 0; i--) v = v << 8 | u.b[i];     /* little-endian */
	return v;
}

/* ── queues ─────────────────────────────────────────────────────────────── */

/* the two event words of VIRTIO_F_EVENT_IDX, behind the rings */
static volatile uint16_t *used_event(const vqueue_t *q)  { return &q->avail[2 + q->size]; }
static volatile uint16_t *avail_event(const vqueue_t *q) { return &q->used[2 + 4 * q->size]; }

/* a ring's pages: their order, and where the used ring starts. -1: no such size */
static int ring_order(uint32_t size, uint32_t *used_off)
{
	uint32_t bytes = fw_vring_bytes(size, PAGE_SIZE, used_off);
	int order = 0;
	while (((uint32_t)PAGE_SIZE << order) < bytes) order++;
	return bytes ? order : -1;
}

void vq_free(vqueue_t *q)
{
	uint32_t used_off;
	if (!q->slot) return;
	buddy_free(VIRT_TO_PHYS((uint64_t)q->desc), ring_order(q->size, &used_off));
	kfree(q->slot);
	q->slot = NULL;
}

int vq_init(virtio_dev_t *d, vqueue_t *q, unsigned index, uint32_t max)
{
	uint32_t size = d->ops->queue_max(d, index), used_off;
	while (size > max) size >>= 1;
	int order = ring_order(size, &used_off);
	if (order < 0) { kprintf(KERN_ERR "virtio: queue %u: no size that fits\n", index); return -1; }
	void *pa = buddy_alloc(order);
	memset(q, 0, sizeof *q);
	q->slot = kmalloc(size * sizeof(struct vq_slot));
	if (!pa || !q->slot) goto fail;
	uint8_t *va = (uint8_t *)PHYS_TO_VIRT(pa);
	memset(va, 0, (size_t)PAGE_SIZE << order);
	memset(q->slot, 0, size * sizeof(struct vq_slot));
	q->dev       = d;
	q->index     = (uint16_t)index;
	q->size      = q->nfree = (uint16_t)size;
	q->event_idx = (d->features & VIRTIO_F_EVENT_IDX) != 0;
	q->desc      = (volatile struct vq_desc *)va;
	q->avail     = (volatile uint16_t *)(va + size * sizeof(struct vq_desc));
	q->used      = (volatile uint16_t *)(va + used_off);
	for (uint32_t i = 0; i < size; i++) q->slot[i].next = (uint16_t)(i + 1);
	uint64_t base = (uint64_t)pa;
	if (d->ops->queue_set(d, index, size, base, base + size * sizeof(struct vq_desc), base + used_off) == 0)
		return 0;
fail:
	if (pa) buddy_free((uint64_t)pa, order);
	kfree(q->slot);
	q->slot = NULL;
	return -1;
}

int vq_add(vqueue_t *q, const vq_piece_t *p, int out, int in, void *cookie)
{
	int n = out + in;
	if (n > q->nfree) return -1;
	uint16_t head = q->free_head, at = head, last = head;
	for (int i = 0; i < n; i++) {
		last = at;
		at = q->slot[last].next;
		q->desc[last].addr  = p[i].pa;
		q->desc[last].len   = p[i].len;
		q->desc[last].flags = (uint16_t)((i < out ? 0 : DESC_WRITE) | (i < n - 1 ? DESC_NEXT : 0));
		q->desc[last].next  = at;
	}
	q->free_head = at;
	q->nfree     = (uint16_t)(q->nfree - n);
	q->slot[head].cookie = cookie;
	q->slot[head].last   = last;
	q->slot[head].n      = (uint16_t)n;
	uint16_t idx = q->avail[1];
	q->avail[2 + (idx & (q->size - 1))] = head;
	smp_wmb();                              /* the chain before the index that offers it */
	q->avail[1] = (uint16_t)(idx + 1);
	return 0;
}

void vq_kick(vqueue_t *q)
{
	uint16_t now = q->avail[1], old = q->kicked;
	if (now == old) return;
	q->kicked = now;
	smp_mb();                               /* the index before the look at the device's wish */
	int want = q->event_idx ? (uint16_t)(now - *avail_event(q) - 1) < (uint16_t)(now - old)
	                        : !(q->used[0] & USED_NO_NOTIFY);
	if (want) q->dev->ops->notify(q->dev, q->index);
}

int vq_done(const vqueue_t *q) { return q->used[1] != q->last_used; }

void *vq_take(vqueue_t *q, uint32_t *len)
{
	while (vq_done(q)) {
		smp_rmb();                      /* the index before the entry it covers */
		volatile uint32_t *e = (volatile uint32_t *)(q->used + 2) + 2 * (q->last_used & (q->size - 1));
		uint32_t head = e[0], got = e[1];
		q->last_used++;
		if (q->event_idx && !(q->avail[0] & AVAIL_NO_INTERRUPT)) *used_event(q) = q->last_used;
		if (head >= q->size || !q->slot[head].cookie) continue;   /* no chain of ours: the device's error */
		struct vq_slot *s = &q->slot[head];
		void *c = s->cookie;
		s->cookie = NULL;
		q->slot[s->last].next = q->free_head;
		q->free_head = (uint16_t)head;
		q->nfree = (uint16_t)(q->nfree + s->n);
		if (len) *len = got;
		return c;
	}
	return NULL;
}

void vq_irq(vqueue_t *q, int on)
{
	q->avail[0] = on ? 0 : AVAIL_NO_INTERRUPT;
	/* with event words the flag is not looked at: an event half the numbers
	 * away is as good as none */
	if (q->event_idx) *used_event(q) = (uint16_t)(q->last_used + (on ? 0 : 0x8000));
	smp_mb();                               /* before the caller looks for what came meanwhile */
}
