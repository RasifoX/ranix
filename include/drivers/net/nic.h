/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef DRIVERS_NET_NIC_H
#define DRIVERS_NET_NIC_H

/* What a network driver that may run on either side of the wall is given
 * (docs/DOMAINS.md), and all it uses: its device's registers, memory the device
 * may reach, and a ring of packets shared with the kernel (drivers/net/nic.c).
 * It calls nothing of the kernel's, so the same source is built into the kernel
 * and into a domain image, and what differs between the two is the crossing.
 * It may end between any two of its instructions. The next one, on whichever
 * side, goes on from what is here and in the device's own rings: what the device
 * had received is not lost, and only what it had not sent is sent again.
 *
 * Counters only go up; a counter modulo the ring's size is an index. Each is
 * written by one side. The kernel checks every value the driver writes. */

#ifdef HOST_TEST
#include <stdint.h>
#include <stddef.h>
#else
#include <uapi/types.h>
#endif

#define NIC_SLOT      2048       /* bytes of one packet's place */
#define NIC_TX_OFF    64         /* where a packet to send starts in it: room before it for what the device wants there */
#define NIC_RING_MAX  256        /* packets in flight each way, at most; both sizes are powers of two */

typedef struct {
	/* the kernel's */
	_Alignas(64) volatile uint32_t tx_head;     /* packets given to send */
	volatile uint32_t              rx_tail;     /* received packets it is done with: their slots are the driver's again */
	/* the driver's */
	_Alignas(64) volatile uint32_t tx_tail;     /* packets the device is done with, in the order they were given */
	volatile uint32_t              rx_head;     /* packets received, an empty entry for what the device said that cannot be */
	/* what a driver leaves to the next one, beside the two above */
	volatile uint32_t              tx_given;    /* packets handed to the device */
	volatile uint32_t              tx_seen;     /* used entries looked at that say what the device sent */
	volatile uint32_t              rx_base;     /* rx_head when the device had received nothing: the rest, one used entry each */
	volatile uint32_t              live;        /* the device's rings are the ones these count in */
	/* of the driver's, but only shown (/proc/domains) */
	uint32_t                       note[4];     /* sending: buffers handed to the device and got back; receiving: the same */
	uint32_t                       bad;         /* things the device said that cannot be */
	uint32_t                       again;       /* packets sent again, because the driver before did not get to hear of them */
	uint64_t                       again_bytes;
	uint8_t                        mac[6];      /* set before the driver says it is ready */
	/* for a driver in a domain, written anew before each start: what is in nic_env_t */
	_Alignas(64) uint32_t          ntx, nrx, notify_mul;
	/* packet n to send is in transmit slot n % ntx */
	_Alignas(64) uint16_t          tx_len[NIC_RING_MAX];
	struct { uint16_t slot, off, len, zero; } rx[NIC_RING_MAX];   /* slot: of the receive slots; len 0: nothing in it */
} nic_ring_t;

/* where the device's registers are, by what they are for */
enum { NIC_REG_COMMON = 0, NIC_REG_NOTIFY, NIC_REG_DEVICE, NIC_REGS };

typedef struct nic_env {
	nic_ring_t       *ring;
	uint32_t          ntx, nrx;                 /* its sizes */
	uint8_t          *pool;                     /* ntx slots to send from, then nrx to receive into */
	uint64_t          pool_bus;                 /* the device's address for it */
	uint8_t          *mem;                      /* for the device's own rings */
	uint64_t          mem_bus;
	uint32_t          mem_len;
	volatile uint8_t *reg[NIC_REGS];
	uint32_t          reg_len[NIC_REGS];
	uint32_t          notify_mul;               /* virtio: bytes between two queues' doorbells */
	/* the device is reset and knows no address of an earlier driver: let it reach memory */
	long            (*dma_on)(void *cookie);
	void             *cookie;
} nic_env_t;

/* what a run is for */
#define NIC_RUN_TX  1
#define NIC_RUN_RX  2

/* A driver in a domain: what its grants are called, and its operations */
enum { NIC_TAG_RING = 1, NIC_TAG_POOL, NIC_TAG_MEM, NIC_TAG_REG };   /* NIC_TAG_REG + NIC_REG_* */
#define NIC_OP_RUN    16         /* DOM_OP_FIRST: (NIC_RUN_*), the driver's answer */

#endif
