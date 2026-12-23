/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef DRIVERS_NET_VNET_H
#define DRIVERS_NET_VNET_H

#include <drivers/net/nic.h>

/* one of the device's queues: a split virtqueue (virtio 1.2, 2.7) */
typedef struct {
	uint32_t                    size;       /* a power of two */
	uint32_t                    given;      /* buffers put on the available ring so far */
	uint32_t                    seen;       /* used entries looked at so far */
	struct vnet_desc           *desc;
	volatile uint16_t          *avail;      /* flags, index, ring[size] */
	volatile uint8_t           *used;       /* flags, index, {id, length}[size] */
	volatile uint16_t          *doorbell;
	uint64_t                    bus;        /* the device's address for desc, and what the three take from there on */
	uint32_t                    bytes;
	uint16_t                    index;
} vnet_queue_t;

typedef struct {
	const nic_env_t *env;
	vnet_queue_t     rx, tx;
	uint32_t         tx_next;                /* packets handed to the device */
	uint32_t         rx_back;                /* received slots taken back from the kernel */
	uint8_t          tx_done[NIC_RING_MAX];  /* by descriptor: sent, waiting for those before it */
	uint8_t          rx_given[NIC_RING_MAX]; /* by descriptor: the device has this buffer */
	uint16_t         rx_slot[NIC_RING_MAX];  /* which slot each packet on the ring went up in: not read back from the ring */
} vnet_t;

/* Reset the device and set it going. 0, or a negative errno. */
int  vnet_start(vnet_t *v, const nic_env_t *env);
/* Do what there is to do (NIC_RUN_*). 1: more came meanwhile, run again. */
int  vnet_run(vnet_t *v, uint32_t what);
/* Say something on the ring that cannot be, or (the last one) stop sending without a word, for a test of who
 * reads it. 0, or -EINVAL: no such lie. */
int  vnet_lie(vnet_t *v, uint32_t which);

#endif
