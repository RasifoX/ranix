/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Virtio network cards (virtio 1.2, 5.1): eth0, eth1, ... Frames are not
 * copied: a packet is sent from its skb, whose memory goes back once the device
 * has read it, and one arrives in the skb the stack then takes. The device's
 * header lies in the room before the frame. */
#include <drivers/virtio/virtio.h>
#include <drivers/irqchip/irqchip.h>
#include <kernel/errno.h>
#include <kernel/hal.h>
#include <kernel/irq.h>
#include <kernel/kprintf.h>
#include <kernel/lib/string.h>
#include <kernel/sync.h>
#include <kernel/mm/heap.h>
#include <kernel/net/net.h>
#include <asm/mmu.h>

#define F_MAC       (1ULL << 5)
#define F_MRG_RXBUF (1ULL << 15)     /* with it the header has 12 bytes whatever the version */
enum { C_MAC = 0 };                  /* configuration */
enum { Q_RX, Q_TX };

/* No checksum or segmentation left to the other side, in either direction: the
 * features that would are not asked for, and the header stays zero. */
typedef struct { uint8_t flags, gso_type; uint16_t hdr_len, gso_size, csum_start, csum_offset, num_buffers; } vnet_hdr_t;

#define RING        256
#define FRAME_MAX   1514
#define RX_ALIGN    2                /* puts the IP header behind Ethernet's 14 bytes on a word */
#define TX_WAIT_NS  20000000ULL      /* a full ring is waited on this long, then the packet is dropped */

typedef struct {
	virtio_dev_t *dev;
	netdev_t      net;
	uint32_t      hdr;             /* bytes of header before a frame */
	vqueue_t      rx, tx;
	spinlock_t    tx_lock;         /* senders on any CPU; the receive side has one runner */
	vnet_hdr_t    none;            /* what is sent before every frame */
} vnet_t;

/* ── sending ────────────────────────────────────────────────────────────── */

/* under tx_lock: what the device is done with, as a list to free without it */
static skb_t *tx_finished(vnet_t *v)
{
	skb_t *list = NULL, *s;
	while ((s = vq_take(&v->tx, NULL)) != NULL) { s->next = list; list = s; }
	return list;
}

static void free_list(skb_t *s)
{
	while (s) { skb_t *n = s->next; skb_free(s); s = n; }
}

static int vnet_tx(netdev_t *net, skb_t *skb)
{
	vnet_t *v = net->priv;
	vq_piece_t p[2] = { { VIRT_TO_PHYS((uint64_t)&v->none), v->hdr }, { VIRT_TO_PHYS((uint64_t)skb->data), skb->len } };
	uint64_t end = 0;
	if (skb->len > FRAME_MAX) { skb_free(skb); return -EMSGSIZE; }
	int hold = net_tx_hold();
	for (;;) {
		uint64_t f = spin_lock_irq(&v->tx_lock);
		skb_t *done = tx_finished(v);
		int r = vq_add(&v->tx, p, 2, 0, skb);
		if (r || !hold) vq_kick(&v->tx);        /* to wait for room is to wait for the device */
		spin_unlock_irq(&v->tx_lock, f);
		free_list(done);
		if (r == 0) return 0;
		uint64_t now = arch_mono_ns();
		if (!end) end = now + TX_WAIT_NS;
		if (now >= end) break;
		cpu_relax();
	}
	skb_free(skb);
	return -ENOBUFS;
}

static void vnet_tx_tell(netdev_t *net)
{
	vnet_t *v = net->priv;
	uint64_t f = spin_lock_irq(&v->tx_lock);
	vq_kick(&v->tx);
	spin_unlock_irq(&v->tx_lock, f);
}

/* ── receiving ──────────────────────────────────────────────────────────── */

static int rx_give(vnet_t *v, skb_t *s)
{
	s->data = s->buf + SKB_HEADROOM + RX_ALIGN;
	vq_piece_t p = { VIRT_TO_PHYS((uint64_t)s->data) - v->hdr, v->hdr + FRAME_MAX };
	return vq_add(&v->rx, &p, 0, 1, s);
}

static void rx_fill(vnet_t *v)
{
	while (v->rx.nfree) {
		skb_t *s = skb_alloc();
		if (!s) break;
		if (rx_give(v, s)) { skb_free(s); break; }
	}
	vq_kick(&v->rx);
}

/* The device was never asked to filter (VIRTIO_NET_F_CTRL_RX is not taken): it hands
 * over whatever reaches it, which is what a bridge's port needs. */
static int vnet_promisc(netdev_t *net, int on) { (void)net; (void)on; return 0; }

/* net_poll's: one runner at a time. A frame is taken only with a new buffer to
 * put in its place; without memory it is dropped and its own goes back. */
static void vnet_poll(netdev_t *net)
{
	vnet_t *v = net->priv;
	uint64_t f = spin_lock_irq(&v->tx_lock);
	skb_t *done = tx_finished(v), *s;
	spin_unlock_irq(&v->tx_lock, f);
	free_list(done);
	uint32_t len;
	for (int budget = RING; budget && (s = vq_take(&v->rx, &len)) != NULL; budget--) {
		skb_t *next = len > v->hdr && len <= v->hdr + FRAME_MAX ? skb_alloc() : NULL;
		if (next) {
			skb_t *frame = s;
			frame->len = (uint16_t)(len - v->hdr);
			s = next;
			netdev_rx_enqueue(net, frame);
		} else {
			netdev_rx_drop(net);
		}
		rx_give(v, s);
	}
	rx_fill(v);
}

static void vnet_irq(virtio_dev_t *d) { (void)d; net_rx_wake(); }

/* ── the card ───────────────────────────────────────────────────────────── */

int virtio_net_attach(virtio_dev_t *d)
{
	vnet_t *v = kmalloc(sizeof *v);
	if (!v) return -1;
	memset(v, 0, sizeof *v);
	v->dev = d;
	d->priv = v;
	if (virtio_start(d, F_MAC | F_MRG_RXBUF | VIRTIO_F_EVENT_IDX) ||
	    vq_init(d, &v->rx, Q_RX, RING) || vq_init(d, &v->tx, Q_TX, RING)) {
		virtio_failed(d);
		kfree(v);
		return -1;
	}
	v->hdr = d->features & (F_MRG_RXBUF | VIRTIO_F_VERSION_1) ? sizeof(vnet_hdr_t) : sizeof(vnet_hdr_t) - 2;
	v->tx_lock = (spinlock_t)SPINLOCK_INIT;
	vq_irq(&v->tx, 0);           /* the next send or poll takes what is sent */
	virtio_ready(d);
	netdev_t *n = &v->net;
	netdev_alloc_name(n, "eth");
	for (unsigned k = 0; k < 6; k++) n->mac[k] = (uint8_t)virtio_config(d, C_MAC + k, 1);
	n->tx      = vnet_tx;
	n->tx_tell = vnet_tx_tell;
	n->promisc = vnet_promisc;
	n->poll    = vnet_poll;      /* every 10 ms too, if an interrupt is lost */
	n->priv    = v;
	n->rx_lock = (spinlock_t)SPINLOCK_INIT;
	n->sysfs_pci = d->sysfs_pci;
	rx_fill(v);
	net_register(n);
	d->on_queue = vnet_irq;
	virtio_irq_on(d, "virtio-net");
	return 0;
}
