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

/* /proc/net/arp: slot i of the table; 0 filled, 1 empty, -1 past the end */
typedef struct { netdev_t *dev; uint32_t ip; uint8_t mac[6]; int complete; } arp_neigh_t;
int  arp_neigh_get(int i, arp_neigh_t *out);
void arp_init(void);   /* the tick that asks again and gives up (net_init) */

#endif
