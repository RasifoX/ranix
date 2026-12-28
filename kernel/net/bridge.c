/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A bridge (IEEE 802.1D's forwarding, without the spanning tree): a switch whose ports
 * are devices, and which is itself a device of the machine, one more station on it.
 * It learns which address is behind which port from what comes in, sends a frame for a
 * known one there and every other one everywhere. */
#include <kernel/net/vlink.h>
#include <kernel/errno.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/net/arp.h>
#include <kernel/net/eth.h>
#include <kernel/net/ipv6.h>
#include <kernel/net/netlink.h>
#include <kernel/net/socket.h>
#include <kernel/sched.h>
#include <kernel/sync.h>

#define FDB_SIZE 1024                  /* addresses a bridge knows; a newer one takes its slot */
#define FDB_LIFE (300ULL * TIMER_HZ)   /* 802.1D's ageing time */

typedef struct { uint8_t mac[6]; netdev_t *port; uint64_t seen; } fdb_t;
typedef struct { netdev_t *ports; fdb_t fdb[FDB_SIZE]; } bridge_t;   /* link_lock */

static fdb_t *fdb_slot(bridge_t *b, const uint8_t *m)
{
	uint32_t h = (uint32_t)m[5] | (uint32_t)m[4] << 8 | (uint32_t)m[3] << 16 | (uint32_t)m[2] << 24;
	h = (h ^ m[1] ^ (uint32_t)m[0] << 7) * 2654435761u;
	return &b->fdb[h >> 22];
}

static skb_t *frame_copy(const skb_t *s)
{
	skb_t *c = skb_alloc_big(s->len);
	if (!c) return NULL;
	memcpy(c->data, s->data, s->len);
	c->len = s->len;
	return c;
}

/* The n-th port a frame from `from` (NULL: the bridge itself) goes to when its
 * address is not known. */
static netdev_t *port_at(netdev_t *br, const netdev_t *from, int n)
{
	uint64_t f = spin_lock_irq(&link_lock);
	netdev_t *p = br->dead ? NULL : ((bridge_t *)br->priv)->ports;   /* a dead one's priv goes */
	for (; p; p = p->port_next)
		if ((p != from || p->hairpin) && netdev_usable(p) && !n--) break;
	spin_unlock_irq(&link_lock, f);
	return p;
}

static void flood(netdev_t *br, const netdev_t *from, const skb_t *skb)
{
	netdev_t *p;
	for (int n = 0; (p = port_at(br, from, n)) != NULL; n++) {
		skb_t *c = frame_copy(skb);
		if (!c) return;
		netdev_tx(p, c);
	}
}

/* the port an address was last heard on, NULL: none, or too long ago */
static netdev_t *find(netdev_t *br, const uint8_t *mac)
{
	uint64_t f = spin_lock_irq(&link_lock);
	fdb_t *e = br->dead ? NULL : fdb_slot(br->priv, mac);
	netdev_t *p = e && e->port && !memcmp(e->mac, mac, 6) && kernel_ticks - e->seen < FDB_LIFE ? e->port : NULL;
	spin_unlock_irq(&link_lock, f);
	return p;
}

static int bridge_tx(netdev_t *br, skb_t *skb)
{
	netdev_t *p = skb->len >= sizeof(eth_hdr_t) && !(skb->data[0] & 1) ? find(br, skb->data) : NULL;
	if (p) { netdev_tx(p, skb); return 0; }
	flood(br, NULL, skb);
	skb_free(skb);
	return 0;
}

/* The poller's only, which is one task at a time. */
void bridge_rx(netdev_t *port, skb_t *skb)
{
	const uint8_t *dst = skb->data, *src = skb->data + 6;
	int own = 0;
	uint64_t f = spin_lock_irq(&link_lock);
	netdev_t *br = port->master;
	bridge_t *b = br && !br->dead && !br->admin_down ? br->priv : NULL;
	/* 01:80:c2:00:00:0x is for the next switch alone, never passed on (802.1D 7.12.6) */
	static const uint8_t next_only[5] = { 0x01, 0x80, 0xc2, 0, 0 };
	if (b && !(src[0] & 1) && (memcmp(dst, next_only, 5) || dst[5] > 15)) {
		fdb_t *e = fdb_slot(b, src);
		memcpy(e->mac, src, 6);
		e->port = port;
		e->seen = kernel_ticks;
		own = !memcmp(dst, br->mac, 6);
		for (netdev_t *p = b->ports; p && !own; p = p->port_next) own = !memcmp(dst, p->mac, 6);
	} else {
		b = NULL;
	}
	spin_unlock_irq(&link_lock, f);
	if (!b) { skb_free(skb); return; }
	int many = dst[0] & 1;
	if (!own) {
		netdev_t *p = many ? NULL : find(br, dst);
		if (p) {
			if (p != port || p->hairpin) netdev_tx(p, skb);
			else skb_free(skb);
			return;
		}
		flood(br, port, skb);
	}
	if (!own && !many) { skb_free(skb); return; }
	atomic_fetch_add64(&br->rx_packets, 1);
	atomic_fetch_add64(&br->rx_bytes, skb->len);
	if (own) memcpy(skb->data, br->mac, 6);              /* a port's address is the machine's too */
	eth_rx(br, skb);
}

/* A bridge that was given no address has the lowest of its ports', so that it is the
 * same one whichever came first. */
static void bridge_mac(netdev_t *br)
{
	uint8_t low[6];
	int have = 0;
	uint64_t f = spin_lock_irq(&link_lock);
	for (netdev_t *p = br->dead ? NULL : ((bridge_t *)br->priv)->ports; p; p = p->port_next)
		if (!have || memcmp(p->mac, low, 6) < 0) { memcpy(low, p->mac, 6); have = 1; }
	have = have && !br->mac_set && memcmp(low, br->mac, 6);
	if (have) memcpy(br->mac, low, 6);
	spin_unlock_irq(&link_lock, f);
	if (!have) return;
	arp_forget_dev(br);
	if (!br->ip6_cnf.disable_ipv6) ipv6_linklocal_from_mac(br->mac, &br->ip6_ll);
	arp_announce(br);
}

int bridge_add_port(netdev_t *br, netdev_t *d)
{
	if (br->kind != &bridge_kind) return -EOPNOTSUPP;
	/* a radio's station cannot speak for others; a bridge in a bridge is a loop */
	if (netdev_is_loopback(d) || d->wif || d->kind == &bridge_kind) return -EINVAL;
	if (!d->kind && !d->promisc) return -EOPNOTSUPP;   /* the frames for the others behind it would never come in */
	uint64_t f = spin_lock_irq(&link_lock);
	int r = br->dead || d->dead ? -ENODEV : br->net_ns != d->net_ns ? -EINVAL : d->master ? -EBUSY : 0;
	if (!r) {
		bridge_t *b = br->priv;
		netdev_t **end = &b->ports;
		while (*end) end = &(*end)->port_next;
		d->port_next = NULL;
		d->hairpin = 0;
		*end = d;
		d->master = br;
	}
	spin_unlock_irq(&link_lock, f);
	if (!r && d->promisc && (r = d->promisc(d, 1))) bridge_del_port(d);
	if (r) return r;
	bridge_mac(br);
	netlink_link_notify(d);
	return 0;
}

void bridge_del_port(netdev_t *d)
{
	uint64_t f = spin_lock_irq(&link_lock);
	netdev_t *br = d->master;
	bridge_t *b = br ? br->priv : NULL;
	if (b) {
		for (netdev_t **p = &b->ports; *p; p = &(*p)->port_next)
			if (*p == d) { *p = d->port_next; break; }
		for (int i = 0; i < FDB_SIZE; i++) if (b->fdb[i].port == d) b->fdb[i].port = NULL;
		d->master = NULL;
	}
	spin_unlock_irq(&link_lock, f);
	if (!b) return;
	if (d->promisc) d->promisc(d, 0);
	bridge_mac(br);
	if (!d->dead) netlink_link_notify(d);
}

static int bridge_carrier(netdev_t *br)
{
	return !br->admin_down && port_at(br, NULL, 0) != NULL;
}

static int bridge_init(netdev_t *br)
{
	br->priv = kmalloc(sizeof(bridge_t));
	if (!br->priv) return -ENOMEM;
	memset(br->priv, 0, sizeof(bridge_t));
	return 0;
}

static void bridge_stop(netdev_t *br)
{
	bridge_t *b = br->priv;
	while (b->ports) bridge_del_port(b->ports);
}

/* IFLA_BR_*. The times and the group address of a protocol that is not run can be
 * said; what would have to be done and is not (the spanning tree, VLANs) cannot. */
static int bridge_option(netdev_t *br, uint16_t type, const uint8_t *v, size_t n)
{
	enum { FORWARD_DELAY = 1, HELLO_TIME, MAX_AGE, AGEING_TIME, STP_STATE, PRIORITY, VLAN_FILTERING,
	       MCAST_SNOOPING = 23 };
	(void)br;
	switch (type) {
	case FORWARD_DELAY: case HELLO_TIME: case MAX_AGE: case PRIORITY: return 0;
	case MCAST_SNOOPING: return 0;   /* it only spares ports what they did not ask for */
	case STP_STATE: case VLAN_FILTERING:
		for (size_t i = 0; i < n; i++) if (v[i]) return -EOPNOTSUPP;
		return 0;
	default: return -EOPNOTSUPP;
	}
}

/* IFLA_BRPORT_*: a frame may go back where it came from (hairpin). The rest only as
 * it is: learning and flooding on, everything else off. */
int bridge_port_option(netdev_t *d, uint16_t type, const uint8_t *v, size_t n)
{
	enum { MODE = 4, LEARNING = 8, UNICAST_FLOOD = 9, MCAST_FLOOD = 27, BCAST_FLOOD = 30 };
	if (!d->master) return -EINVAL;
	if (n != 1) return -EOPNOTSUPP;
	if (type == MODE) { d->hairpin = *v != 0; return 0; }
	int on = type == LEARNING || type == UNICAST_FLOOD || type == MCAST_FLOOD || type == BCAST_FLOOD;
	return (*v != 0) == on ? 0 : -EOPNOTSUPP;
}

const link_kind_t bridge_kind = { .name = "bridge", .tx = bridge_tx, .carrier = bridge_carrier,
                                  .init = bridge_init, .stop = bridge_stop, .option = bridge_option };
