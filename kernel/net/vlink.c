/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The devices of RTM_NEWLINK (vlink.h): making, removing, veth and dummy.
 *
 * The network code holds plain pointers to devices, from a socket's to a route's. So
 * the memory of a removed one is never given to anything but a later one of these: one
 * that a task still has its hand on is down and in no list, and what is sent on it is
 * dropped. It waits VLINK_REST before it is one again. */
#include <kernel/net/vlink.h>
#include <kernel/csprng.h>
#include <kernel/errno.h>
#include <kernel/ktimer.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/net/arp.h>
#include <kernel/net/ipv6.h>
#include <kernel/net/netlink.h>
#include <kernel/net/socket.h>
#include <kernel/sched.h>
#include <kernel/sync.h>

#define VLINK_REST   (2 * TIMER_HZ)
#define VETH_BACKLOG 1000            /* frames that wait at an end, as Linux's netdev_max_backlog */

spinlock_t link_lock = SPINLOCK_INIT;

/* Frames wait in the end they arrive at until the poller's round, which takes them
 * into the device's queue: so a sender that is faster than it is told by drops, not
 * by memory running out. */
typedef struct { spinlock_t lock; skb_t *head, *tail; int n; } veth_t;

static netdev_t *resting, **resting_end = &resting;   /* link_lock; the longest there first */

static netdev_t *vlink_alloc(void)
{
	uint64_t f = spin_lock_irq(&link_lock);
	netdev_t *d = resting;
	if (d && kernel_ticks - d->dead < VLINK_REST) d = NULL;
	if (d && !(resting = d->rest_next)) resting_end = &resting;
	spin_unlock_irq(&link_lock, f);
	if (!d) d = kmalloc(sizeof(*d));
	if (d) memset(d, 0, sizeof(*d));
	return d;
}

void vlink_free(netdev_t *d)
{
	veth_t *q = d->kind == &veth_kind ? d->priv : NULL;
	while (q && q->head) { skb_t *s = q->head; q->head = s->next; skb_free(s); }
	if (d->priv) kfree(d->priv);      /* dead under link_lock: nobody looks at it any more */
	d->priv = NULL;
	uint64_t f = spin_lock_irq(&link_lock);
	d->dead = kernel_ticks ? kernel_ticks : 1;
	d->rest_next = NULL;
	*resting_end = d;
	resting_end = &d->rest_next;
	spin_unlock_irq(&link_lock, f);
}

const link_kind_t *vlink_kind(const uint8_t *name, size_t n)
{
	static const link_kind_t *const all[] = { &veth_kind, &dummy_kind, &bridge_kind };
	if (n && !name[n - 1]) n--;
	for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); i++)
		if (strlen(all[i]->name) == n && !memcmp(all[i]->name, name, n)) return all[i];
	return NULL;
}

netdev_t *vlink_make(const link_kind_t *k, net_namespace_t *ns, const char *want, int ifindex, int *err)
{
	char pattern[IFNAMSIZ];
	netdev_t *d = vlink_alloc();
	*err = -ENOMEM;
	if (!d) return NULL;
	d->kind = k;
	d->tx = k->tx;
	d->link_check = k->carrier;
	d->admin_down = 1;
	d->rx_lock = (spinlock_t)SPINLOCK_INIT;
	csprng_bytes(d->mac, 6);
	d->mac[0] = (uint8_t)((d->mac[0] & 0xfe) | 2);       /* one station's, given locally */
	if (k->init && (*err = k->init(d))) { vlink_free(d); return NULL; }
	if (!*want) {
		size_t n = strlen(k->name);
		memcpy(pattern, k->name, n);
		memcpy(pattern + n, "%d", 3);
		want = pattern;
	}
	if ((*err = net_link_add(d, ns, want, ifindex))) {
		if (k->stop) k->stop(d);
		vlink_free(d);
		return NULL;
	}
	return d;
}

/* What its carrier is now; told when it is another one. */
static void vlink_look(netdev_t *d)
{
	int up = d->link_check(d);
	if (up != d->link_up) netdev_carrier(d, up);
}

void vlink_pair(netdev_t *a, netdev_t *b)
{
	uint64_t f = spin_lock_irq(&link_lock);
	a->peer = b;
	b->peer = a;
	spin_unlock_irq(&link_lock, f);
}

/* d or something it stands on went up or down: so may the other end and the bridge */
void vlink_admin(netdev_t *d)
{
	netdev_t *also[3];
	int n = 0;
	uint64_t f = spin_lock_irq(&link_lock);
	if (d->peer) also[n++] = d->peer;
	if (d->master) also[n++] = d->master;
	if (d->peer && d->peer->master && d->peer->master != d->master) also[n++] = d->peer->master;
	spin_unlock_irq(&link_lock, f);
	if (d->kind) vlink_look(d);
	for (int i = 0; i < n; i++) if (also[i]->kind) vlink_look(also[i]);
}

void vlink_leave(netdev_t *d)
{
	netdev_t *br = d->master;
	if (!br) return;
	bridge_del_port(d);
	vlink_look(br);
}

/* May be called where nothing may sleep: the poller removes a dead namespace's. */
int vlink_del(netdev_t *d)
{
	uint64_t f = spin_lock_irq(&link_lock);
	if (!d->kind || d->dead) {
		spin_unlock_irq(&link_lock, f);
		return d->kind ? -ENODEV : -EOPNOTSUPP;
	}
	netdev_t *p = d->peer;
	d->dead = 1;
	if (p) { p->dead = 1; p->peer = NULL; d->peer = NULL; }
	spin_unlock_irq(&link_lock, f);
	for (netdev_t *e = d; e; e = e == d ? p : NULL) {
		vlink_leave(e);
		if (e->kind->stop) e->kind->stop(e);
		net_link_drop(e);
	}
	net_rx_wake();   /* the poller lets go of them */
	return 0;
}

int vlink_set_mac(netdev_t *d, const uint8_t mac[6])
{
	static const uint8_t none[6];
	if (!d->kind) return -EOPNOTSUPP;                    /* a card's: its driver has no way */
	if ((mac[0] & 1) || !memcmp(mac, none, 6)) return -EADDRNOTAVAIL;
	memcpy(d->mac, mac, 6);
	d->mac_set = 1;
	arp_forget_dev(d);
	if (!d->ip6_cnf.disable_ipv6) ipv6_linklocal_from_mac(d->mac, &d->ip6_ll);
	netlink_link_notify(d);
	arp_announce(d);
	return 0;
}

/* ── veth: what one end is given comes in at the other ──────── */

static void veth_poll(netdev_t *d)
{
	veth_t *v = d->priv;
	/* The queue is emptied a part at a time (NET_ROUND): more put into it before it is
	 * empty would have no limit where frames go round in a loop of bridges. */
	if (__atomic_load_n(&d->rx_head, __ATOMIC_RELAXED)) {
		if (__atomic_load_n(&v->head, __ATOMIC_RELAXED)) net_rx_wake();   /* the next round's */
		return;
	}
	uint64_t f = spin_lock_irq(&v->lock);
	skb_t *s = v->head;
	v->head = v->tail = NULL;
	v->n = 0;
	spin_unlock_irq(&v->lock, f);
	while (s) {
		skb_t *next = s->next;
		netdev_rx_enqueue(d, s);
		s = next;
	}
}

static int veth_tx(netdev_t *d, skb_t *skb)
{
	int r = -ENETDOWN;
	uint64_t f = spin_lock_irq(&link_lock);              /* the peer keeps its queue while this is held */
	netdev_t *p = d->peer;
	if (p && !p->dead && !p->admin_down) {
		veth_t *v = p->priv;
		uint64_t g = spin_lock_irq(&v->lock);
		if (v->n < VETH_BACKLOG) {
			skb->next = NULL;
			skb->looped = 0;
			if (v->tail) v->tail->next = skb;
			else         v->head = skb;
			v->tail = skb;
			v->n++;
			r = 0;
		} else {
			r = -ENOBUFS;
			netdev_rx_drop(p);
		}
		spin_unlock_irq(&v->lock, g);
	}
	spin_unlock_irq(&link_lock, f);
	if (r) skb_free(skb);
	net_rx_wake();
	return r;
}

static int veth_carrier(netdev_t *d)
{
	uint64_t f = spin_lock_irq(&link_lock);
	int up = d->peer && !d->admin_down && !d->peer->admin_down;
	spin_unlock_irq(&link_lock, f);
	return up;
}

static int veth_init(netdev_t *d)
{
	veth_t *v = kmalloc(sizeof(*v));
	if (!v) return -ENOMEM;
	*v = (veth_t){ .lock = SPINLOCK_INIT };
	d->priv = v;
	d->poll = veth_poll;
	return 0;
}

const link_kind_t veth_kind = { .name = "veth", .tx = veth_tx, .carrier = veth_carrier, .init = veth_init };

/* ── dummy ───────────────────────────────────────────────────── */

static int dummy_tx(netdev_t *d, skb_t *skb) { (void)d; skb_free(skb); return 0; }
static int dummy_carrier(netdev_t *d) { return !d->admin_down; }

const link_kind_t dummy_kind = { .name = "dummy", .tx = dummy_tx, .carrier = dummy_carrier };
