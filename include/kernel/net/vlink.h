/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#pragma once
#include <kernel/net/net.h>

/* Network devices root makes with RTM_NEWLINK (`ip link add NAME type KIND`): a pair
 * of ends (veth), a switch (bridge), one that drops what it is given (dummy). */

typedef struct link_kind {
	const char *name;
	int  (*tx)(netdev_t *, skb_t *);
	int  (*carrier)(netdev_t *);         /* 1: up as far as this kind can tell */
	int  (*init)(netdev_t *);            /* priv, before anybody sees it; NULL: none */
	void (*stop)(netdev_t *);            /* it is out of every list: what it keeps goes */
	int  (*option)(netdev_t *, uint16_t type, const uint8_t *v, size_t n); /* one of IFLA_INFO_DATA; NULL: none known */
} link_kind_t;

extern const link_kind_t veth_kind, dummy_kind, bridge_kind;
extern spinlock_t link_lock;                 /* master, peer, dead and the bridges' lists */

const link_kind_t *vlink_kind(const uint8_t *name, size_t n);
/* A device of this kind in ns, down; want: its name, may hold one %d, "" for the kind's
 * own; ifindex: its number, 0 for the next. NULL and *err when it cannot be. */
netdev_t *vlink_make(const link_kind_t *k, net_namespace_t *ns, const char *want, int ifindex, int *err);
void vlink_pair(netdev_t *a, netdev_t *b);   /* two new ends of one veth */
int  vlink_del(netdev_t *d);                 /* and its other end */
void vlink_admin(netdev_t *d);               /* set up or down: whose carrier that changes */
int  vlink_set_mac(netdev_t *d, const uint8_t mac[6]);
void vlink_leave(netdev_t *d);               /* out of its bridge, if it is in one */

int  bridge_add_port(netdev_t *br, netdev_t *d);
void bridge_del_port(netdev_t *d);           /* no port: nothing */
void bridge_rx(netdev_t *port, skb_t *skb);  /* a frame that came in on a port */
int  bridge_port_option(netdev_t *port, uint16_t type, const uint8_t *v, size_t n);

/* net.c */
int  net_link_add(netdev_t *dev, net_namespace_t *ns, const char *want, int ifindex);   /* named and registered */
void net_link_drop(netdev_t *dev);           /* out of every list; the poller hands it to vlink_free */
void vlink_free(netdev_t *dev);              /* nobody polls it any more */
