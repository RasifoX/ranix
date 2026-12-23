/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * Virtio over PCI, the "modern" (virtio 1.x) transport: the device's registers
 * live in memory BARs that vendor capabilities point at. Devices that exist
 * only in this form (virtio-gpu) use it; virtio-net and virtio-blk still use
 * the legacy I/O-port transport. Spec: OASIS virtio 1.2, 4.1.4 and 2.7.
 *
 * A driver finds its device, starts it with the features it wants, sets up its
 * queues, says ready, and then owns the descriptors itself: the transport only
 * puts a chain head on the available ring, rings the doorbell and hands back
 * what the device finished.
 */
#ifndef DRIVERS_VIRTIO_PCI_H
#define DRIVERS_VIRTIO_PCI_H

#include <uapi/types.h>
#include <kernel/irq.h>

#define VIRTQ_DESC_F_NEXT  1
#define VIRTQ_DESC_F_WRITE 2       /* the device writes this buffer */
#define VIRTQ_DESC_F_INDIRECT 4    /* the buffer is a table of descriptors, the chain itself */
#define VIRTIO_F_INDIRECT_DESC (1ULL << 28)
#define VIRTQ_MAX 256              /* entries of the largest queue set up here */

typedef struct {
	uint64_t addr;
	uint32_t len;
	uint16_t flags;
	uint16_t next;
} __attribute__((packed)) virtq_desc_t;

typedef struct {
	uint16_t size;                 /* entries, power of two */
	uint16_t index;                /* queue number on the device */
	uint16_t last_used;            /* used entries handed back so far */
	virtq_desc_t      *desc;
	volatile uint16_t *avail;      /* flags, idx, ring[size] */
	volatile uint8_t  *used;       /* flags, idx, {id, len}[size] */
	volatile uint16_t *doorbell;
} virtq_t;

typedef struct {
	uint8_t bus, dev, fn;
	volatile uint8_t *common;      /* common configuration */
	volatile uint8_t *device;      /* device-specific configuration */
	volatile uint8_t *notify;      /* doorbells */
	uint32_t notify_mul;
	uint32_t notify_len;           /* bytes mapped at notify */
	uint32_t device_len;           /* and at device */
	uint32_t common_len;           /* and at common */
	uint64_t common_phys, notify_phys, device_phys;   /* where each is, for a driver that maps them itself */
	uint64_t features;             /* what both sides agreed on */
	int      irq;                  /* the queues' interrupt has a vector (virtio_pci_irq) */
} virtio_pci_t;

/* Find the first modern PCI function of virtio device type `type` (16 = GPU)
 * and map its registers. 0 on success. */
int  virtio_pci_find(uint16_t type, virtio_pci_t *vp);
/* The same for the function vp->bus, dev, fn, whatever its id: a transitional
 * device (0x1000 to 0x103f) has the modern registers as well. */
int  virtio_pci_open(virtio_pci_t *vp);
/* Reset, then offer `want` (VIRTIO_F_VERSION_1 is always added). 0 when the
 * device accepted; vp->features holds the result. */
int  virtio_pci_start(virtio_pci_t *vp, uint64_t want);
/* The queues set up after this interrupt through h (MSI-X entry 0). They start
 * with their interrupt off: virtq_irq. 0, or -1: no such interrupt, poll. */
int  virtio_pci_irq(virtio_pci_t *vp, irq_handler_t h, const char *name);
/* Queue `index` with at most `size` (and VIRTQ_MAX) entries. 0 on success. */
int  virtio_pci_queue(virtio_pci_t *vp, uint16_t index, uint16_t size, virtq_t *q);
void virtio_pci_ready(virtio_pci_t *vp);      /* DRIVER_OK: the device may run */
void virtio_pci_fail(virtio_pci_t *vp);       /* FAILED: we gave up on it */

/* Offer the chain starting at descriptor `head`; the device looks at the next
 * virtq_ring (the doorbell; it may also ring with nothing new). kick: both. */
void virtq_add(virtq_t *q, uint16_t head);
void virtq_ring(virtq_t *q);
void virtq_kick(virtq_t *q, uint16_t head);
/* Interrupt when a chain is finished, or not. After switching it on, look at the
 * queue once more: what was finished before does not interrupt. */
void virtq_irq(virtq_t *q, int on);
/* Chains offered and finished since the start, both modulo 2^16. */
static inline uint16_t virtq_offered(const virtq_t *q) { return q->avail[1]; }
static inline uint16_t virtq_finished(const virtq_t *q) { return *(const volatile uint16_t *)(q->used + 2); }
/* Has the device finished something that was not popped yet. */
static inline int virtq_pending(const virtq_t *q) { return virtq_finished(q) != q->last_used; }
/* The next chain the device finished: 1 and its head (and bytes written), or 0. */
int  virtq_pop(virtq_t *q, uint16_t *head, uint32_t *len);

#endif
