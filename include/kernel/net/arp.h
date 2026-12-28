/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef _KERNEL_NET_ARP_H
#define _KERNEL_NET_ARP_H

#include <kernel/net/net.h>

void arp_rx(netdev_t *dev, skb_t *skb);
/* Lookup MAC for ip; returns 0 on hit (mac_out filled), -1 on miss (sends request) */
void arp_hold(netdev_t *dev, uint32_t ip, skb_t *skb);
int  arp_lookup(netdev_t *dev, uint32_t ip, uint8_t *mac_out);
void arp_forget_dev(netdev_t *dev);   /* a device going away: its entries */
void arp_announce(netdev_t *dev);    /* up, or with another address of its own: said when arp_notify asks for it */
void arp_link_lost(netdev_t *dev);    /* its carrier went: all it learned */

/* SIOCSARP, SIOCGARP, SIOCDARP; the last two -1 when there is no such neighbour */
void arp_set(netdev_t *dev, uint32_t ip, const uint8_t *mac, int perm);
int  arp_get(netdev_t *dev, uint32_t ip, uint8_t *mac, int *perm);
int  arp_del(netdev_t *dev, uint32_t ip);

/* /proc/net/arp: slot i of the table; 0 filled, 1 empty, -1 past the end */
typedef struct { netdev_t *dev; uint32_t ip; uint8_t mac[6]; int complete; } arp_neigh_t;
int  arp_neigh_get(const net_namespace_t *ns, int i, arp_neigh_t *out);
void arp_init(void);   /* the tick that asks again and gives up (net_init) */

#endif
