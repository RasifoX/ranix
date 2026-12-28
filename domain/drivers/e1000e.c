/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Intel 82574L (8086:10d3), a PCI Express gigabit card, as a driver in a file
 * of its own: loaded with insmod, it runs in a domain (docs/DOMAINS.md) and
 * sees its card's registers, the memory the card works on and the ring of
 * packets (drivers/net/nic.h), nothing else. The kernel has no driver for this
 * card built in.
 *
 * Provenance. Original code, from Intel's 82574 GbE Controller Family Datasheet
 * (section numbers below are its); no other driver was read for it.
 *
 * Model. Legacy descriptors, a slot of the pool to each, no offloads. The card
 * has 256 descriptors each way and is given at most 255 of them: head equal to
 * tail means none. Received packets go up in the order the card filled them, so
 * their slots come back in that order too. A driver that starts again after
 * another resets the card and sends again whatever was not reported as sent. */
#include "rt.h"
#include <asm/domain.h>
#include <drivers/net/nic.h>
#include <kernel/errno.h>

DOMAIN_DRIVER("e1000e", DOM_DRIVER_NET, 1u << 0, { 0x8086, 0x10d3 });

#define N          256u          /* descriptors each way: the ring's most, and 4096 bytes */

/* registers (10.2) */
#define CTRL       0x0000
#define STATUS     0x0008
#define CTRL_EXT   0x0018
#define ICR        0x00C0
#define IMS        0x00D0
#define IMC        0x00D8
#define EIAC       0x00DC
#define IVAR       0x00E4
#define EITR0      0x00E8
#define RCTL       0x0100
#define TCTL       0x0400
#define TIPG       0x0410
#define RDBAL      0x2800
#define RDBAH      0x2804
#define RDLEN      0x2808
#define RDH        0x2810
#define RDT        0x2818
#define TDBAL      0x3800
#define TDBAH      0x3804
#define TDLEN      0x3808
#define TDH        0x3810
#define TDT        0x3818
#define TXDCTL     0x3828
#define MTA        0x5200
#define RAL0       0x5400
#define RAH0       0x5404

#define CTRL_NO_MASTER   (1u << 2)
#define CTRL_SLU         (1u << 6)
#define CTRL_RST         (1u << 26)
#define STATUS_MASTER    (1u << 19)
#define EXT_PBA_CLR      (1u << 31)      /* pending messages are cleared as they are sent */
#define INT_LSC          (1u << 2)
#define INT_RXQ0         (1u << 20)
#define INT_OTHER        (1u << 24)
#define IVAR_RXQ0        (0u | 1u << 3)  /* message 0, valid */
#define IVAR_OTHER       (0u << 16 | 1u << 19)
#define EITR_US(us)      ((us) * 4)      /* units of 256 ns, about */
#define RCTL_EN          (1u << 1)
#define RCTL_MPE         (1u << 4)       /* every multicast: the stack filters */
#define RCTL_BAM         (1u << 15)
#define RCTL_SECRC       (1u << 26)      /* the check sequence stays with the card */
#define TCTL_EN          (1u << 1)
#define TCTL_PSP         (1u << 3)       /* short packets are padded */
#define TCTL_COLLISIONS  (0x0Fu << 4 | 0x3Fu << 12)
#define TIPG_COPPER      (8u | 8u << 10 | 6u << 20)
#define TXDCTL_ONE       (1u << 22)      /* always written as 1 (10.2.6) */
#define RAH_VALID        (1u << 31)

/* legacy descriptors (7.1.4, 7.2.2) */
typedef struct { uint64_t addr; uint16_t len, csum; uint8_t status, errors; uint16_t special; } rxd_t;
typedef struct { uint64_t addr; uint16_t len; uint8_t cso, cmd, status, css; uint16_t special; } txd_t;
_Static_assert(sizeof(rxd_t) == 16 && sizeof(txd_t) == 16, "descriptors are 16 bytes");
#define D_DONE     1u                    /* in status */
#define RX_LAST    2u                    /* the packet ends in this buffer */
#define RX_BAD     0x97u                 /* errors: check sequence, symbol, sequence, carrier, data */
#define TX_CMD     (1u | 1u << 1 | 1u << 3)   /* the whole packet, add the check sequence, report */

static volatile uint8_t *regs;
static nic_ring_t       *ring;
static uint64_t          pool;           /* the card's address for it */
static volatile rxd_t   *rx;
static volatile txd_t   *tx;
static uint32_t          tx_base, rx_base;   /* the counters when descriptor 0 was the next one */
static uint32_t          tx_next, tx_done, rx_next, rx_back;

static uint32_t rd(uint32_t r) { return *(volatile uint32_t *)(regs + r); }
static void wr(uint32_t r, uint32_t v) { *(volatile uint32_t *)(regs + r) = v; }
/* memory before the doorbell that follows, and what was read before what is read next */
static void barrier(void) { __asm__ volatile("" ::: "memory"); }
/* about n us: a read goes to the card and back */
static void wait(uint32_t n) { while (n--) (void)rd(STATUS); }

static int wait_clear(uint32_t r, uint32_t bit)
{
	for (int i = 0; i < 20000; i++) {
		if (!(rd(r) & bit)) return 0;
		wait(1);
	}
	return -ETIME;
}

static void rx_give(uint32_t n)          /* the slot of packet n back to the card */
{
	uint32_t i = (n - rx_base) % N;
	rx[i].addr = pool + (N + i) * NIC_SLOT;
	rx[i].status = 0;
}

static long start(const dom_boot_t *b)
{
	const dom_grant_t *r = dom_grant(b, NIC_TAG_RING), *p = dom_grant(b, NIC_TAG_POOL),
	                  *m = dom_grant(b, NIC_TAG_MEM), *g = dom_grant(b, NIC_TAG_REG);
	if (b->abi != DOM_ABI || !r || !p || !m || !g || m->len < 2 * N * sizeof(rxd_t)) return -EINVAL;
	ring = (nic_ring_t *)(uintptr_t)r->va;
	regs = (volatile uint8_t *)(uintptr_t)g->va;
	pool = p->bus;
	rx = (volatile rxd_t *)(uintptr_t)m->va;
	tx = (volatile txd_t *)(uintptr_t)(m->va + N * sizeof(rxd_t));
	if (ring->ntx != N || ring->nrx != N) return -EINVAL;

	/* 4.6.1: quiet, no transfer under way, then the reset, then quiet again */
	wr(IMC, ~0u);
	wr(CTRL, rd(CTRL) | CTRL_NO_MASTER);
	(void)wait_clear(STATUS, STATUS_MASTER);
	wr(CTRL, rd(CTRL) | CTRL_RST);
	wait(20);
	if (wait_clear(CTRL, CTRL_RST)) return -ETIME;
	wait(1000);                              /* it reads its settings back in (4.6.1) */
	wr(IMC, ~0u);
	(void)rd(ICR);
	long e = arch_dom_syscall(DOM_SYS_DMA_ON, 0, 0);
	if (e) return e;

	uint32_t lo = rd(RAL0), hi = rd(RAH0);
	if (!(hi & RAH_VALID) || (lo & 1) || !(lo | (hi & 0xFFFF))) return -ENODEV;
	for (int i = 0; i < 6; i++) ring->mac[i] = (uint8_t)((i < 4 ? lo >> 8 * i : hi >> 8 * (i - 4)));

	tx_base = tx_next = tx_done = ring->tx_tail;
	rx_base = rx_next = ring->rx_head;
	rx_back = rx_next + N - 1;               /* given to the card up to here */
	ring->tx_given = tx_next;
	for (uint32_t i = 0; i < N; i++) { rx_give(rx_base + i); tx[i].status = 0; }
	barrier();

	wr(CTRL, rd(CTRL) | CTRL_SLU);
	for (uint32_t i = 0; i < 128; i++) wr(MTA + 4 * i, 0);
	wr(RDBAL, (uint32_t)m->bus);
	wr(RDBAH, (uint32_t)(m->bus >> 32));
	wr(RDLEN, N * sizeof(rxd_t));
	wr(RDH, 0);
	wr(RCTL, RCTL_EN | RCTL_MPE | RCTL_BAM | RCTL_SECRC);
	wr(RDT, N - 1);
	uint64_t t = m->bus + N * sizeof(rxd_t);
	wr(TDBAL, (uint32_t)t);
	wr(TDBAH, (uint32_t)(t >> 32));
	wr(TDLEN, N * sizeof(txd_t));
	wr(TDH, 0);
	wr(TDT, 0);
	wr(TXDCTL, rd(TXDCTL) | TXDCTL_ONE);
	wr(TIPG, TIPG_COPPER);
	wr(TCTL, TCTL_EN | TCTL_PSP | TCTL_COLLISIONS);

	/* one message for what came in and for the link; the card clears the causes itself */
	wr(IVAR, IVAR_RXQ0 | IVAR_OTHER);
	wr(CTRL_EXT, rd(CTRL_EXT) | EXT_PBA_CLR);
	wr(EIAC, INT_RXQ0 | INT_OTHER);
	wr(EITR0, EITR_US(20));
	wr(IMS, INT_RXQ0 | INT_OTHER | INT_LSC);
	return 0;
}

static void send(void)
{
	while (tx_done != tx_next && tx[(tx_done - tx_base) % N].status & D_DONE) tx_done++;
	uint32_t head = ring->tx_head, first = tx_next;
	barrier();
	for (; tx_next != head && tx_next - tx_done < N - 1; tx_next++) {
		volatile txd_t *d = &tx[(tx_next - tx_base) % N];
		d->addr = pool + (uint64_t)(tx_next % N) * NIC_SLOT + NIC_TX_OFF;
		d->len = ring->tx_len[tx_next % N];
		d->cso = d->css = 0;
		d->special = 0;
		d->status = 0;
		d->cmd = TX_CMD;
	}
	barrier();
	ring->tx_given = tx_next;
	barrier();
	ring->tx_tail = tx_done;
	if (tx_next != first) wr(TDT, (tx_next - tx_base) % N);
}

/* 1: the ring to the kernel is full and there is more */
static long receive(void)
{
	/* slots the kernel is done with, in the order they went up */
	uint32_t back = ring->rx_tail + N - 1, was = rx_back;
	for (; rx_back != back; rx_back++) rx_give(rx_back);
	barrier();
	if (rx_back != was) wr(RDT, (rx_back - rx_base) % N);
	while (rx_next != rx_back) {
		uint32_t i = (rx_next - rx_base) % N;
		uint8_t st = rx[i].status;
		if (!(st & D_DONE)) return 0;
		barrier();                       /* the rest of it after the bit that says it is there */
		int whole = (st & RX_LAST) && !(rx[i].errors & RX_BAD);
		ring->rx[rx_next % N].slot = (uint16_t)i;
		ring->rx[rx_next % N].off = 0;
		ring->rx[rx_next % N].len = whole ? rx[i].len : 0;
		if (!whole) ring->bad++;
		barrier();
		ring->rx_head = ++rx_next;
	}
	return 1;
}

long dom_main(uint32_t op, uint64_t arg)
{
	switch (op) {
	case DOM_OP_INIT: return start((const dom_boot_t *)(uintptr_t)arg);
	case NIC_OP_RUN: {
		if (arg & NIC_RUN_TX) send();
		return arg & NIC_RUN_RX ? receive() : 0;
	}
	}
	return -ENOSYS;
}
