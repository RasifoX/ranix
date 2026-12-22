/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Virtio devices (OASIS virtio 1.2), whatever bus they sit on. A transport
 * (drivers/virtio/mmio.c, pci.c) finds a device, fills a virtio_dev_t and hands it to
 * virtio_probe, which starts the driver for its type. The drivers know only
 * what is here: features, status, configuration space and split virtqueues. */
#ifndef DRIVERS_VIRTIO_H
#define DRIVERS_VIRTIO_H

#include <kernel/irq.h>
#include <uapi/types.h>

enum { VIRTIO_ID_NET = 1, VIRTIO_ID_BLOCK = 2, VIRTIO_ID_RNG = 4 };

#define VIRTIO_S_ACK         1
#define VIRTIO_S_DRIVER      2
#define VIRTIO_S_DRIVER_OK   4
#define VIRTIO_S_FEATURES_OK 8
#define VIRTIO_S_FAILED      0x80

#define VIRTIO_F_EVENT_IDX   (1ULL << 29)
#define VIRTIO_F_VERSION_1   (1ULL << 32)    /* not there: a device of before 1.0 */

typedef struct virtio_dev virtio_dev_t;

typedef struct {
	uint8_t  (*status)(virtio_dev_t *d);
	void     (*set_status)(virtio_dev_t *d, uint8_t s);
	uint64_t (*features)(virtio_dev_t *d);
	void     (*set_features)(virtio_dev_t *d, uint64_t f);
	uint32_t (*queue_max)(virtio_dev_t *d, unsigned index);     /* 0: no such queue */
	int      (*queue_set)(virtio_dev_t *d, unsigned index, uint32_t size,
	                      uint64_t desc, uint64_t avail, uint64_t used);
	void     (*notify)(virtio_dev_t *d, unsigned index);
	uint32_t (*isr)(virtio_dev_t *d);                           /* why it interrupted; taken back */
	void     (*config)(virtio_dev_t *d, unsigned off, void *buf, unsigned len);
} virtio_ops_t;

#define VIRTIO_ISR_QUEUE  1                  /* a queue has news */
#define VIRTIO_ISR_CONFIG 2                  /* the configuration changed */

struct virtio_dev {
	const virtio_ops_t *ops;
	uint32_t type;                       /* VIRTIO_ID_* */
	uint32_t irq;                        /* kernel/irq.c's number, 0: none, it is polled */
	uint64_t features;                   /* what both sides agreed on */
	volatile uint8_t *regs;              /* the transport's, as are the next two */
	uint32_t version;
	void    *bus;
	int      sysfs_pci;                  /* block_device_t's and netdev_t's field of that name */
	void    (*on_queue)(virtio_dev_t *d);    /* interrupt context: the driver's */
	void    (*on_config)(virtio_dev_t *d);
	irq_action_t line;
	void    *priv;
};

/* A device a transport found: *found is copied. 0 when a driver took it. */
int  virtio_probe(const virtio_dev_t *found);
void virtio_irq_on(virtio_dev_t *d, const char *name);   /* on_queue and on_config are called from here on */

/* Reset, then agree on want (VERSION_1 is always asked for). 0 or -1. */
int  virtio_start(virtio_dev_t *d, uint64_t want);
void virtio_ready(virtio_dev_t *d);          /* the queues are set: the device may run */
void virtio_failed(virtio_dev_t *d);
uint64_t virtio_config(virtio_dev_t *d, unsigned off, unsigned len);     /* a field of 1, 2, 4 or 8 bytes */

/* ── split virtqueue ──────────────────────────────────────────────────────
 * A chain is a list of memory pieces, those the device reads first, then those
 * it writes. The queue's calls are made under a lock of the driver's. */
typedef struct { uint64_t pa; uint32_t len; } vq_piece_t;

typedef struct {
	virtio_dev_t *dev;
	uint16_t index, size;
	uint16_t nfree, free_head;           /* unused descriptors, linked by slot[].next */
	uint16_t last_used;                  /* finished chains taken so far */
	uint16_t kicked;                     /* the available index the device was last told of */
	int      event_idx;
	volatile struct vq_desc *desc;
	volatile uint16_t *avail;            /* flags, idx, ring[size], used_event */
	volatile uint16_t *used;             /* flags, idx, {id, len}[size], avail_event */
	struct vq_slot *slot;                /* one for each descriptor: what the device cannot reach */
} vqueue_t;

int   vq_init(virtio_dev_t *d, vqueue_t *q, unsigned index, uint32_t max);
void  vq_free(vqueue_t *q);                  /* after a reset only: the device forgot it */
/* 0, or -1 with too few descriptors free. The device sees it at vq_kick. */
int   vq_add(vqueue_t *q, const vq_piece_t *p, int out, int in, void *cookie);
void  vq_kick(vqueue_t *q);
void *vq_take(vqueue_t *q, uint32_t *len);   /* a finished chain's cookie and bytes written, or NULL */
int   vq_done(const vqueue_t *q);            /* a finished chain waits */
void  vq_irq(vqueue_t *q, int on);           /* interrupts for finished chains; off is only a hint */

/* the drivers: 0 when the device works */
int  virtio_blk_attach(virtio_dev_t *d);
int  virtio_net_attach(virtio_dev_t *d);

/* A device window on a bus without discovery, as the board's description lists
 * it: 0 when a device was there and has a driver. */
int  virtio_mmio_probe(uint64_t pa, uint64_t size, uint32_t irq);
void virtio_mmio_register(void);             /* every window the device tree lists */
void virtio_pci_register(void);              /* the functions on the PCI buses that have a driver */

#endif
