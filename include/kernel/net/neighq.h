/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef _KERNEL_NET_NEIGHQ_H
#define _KERNEL_NET_NEIGHQ_H

#include <kernel/net/net.h>

/* Packets waiting on a next hop's link address, one queue for ARP (IPv4,
 * 4-byte address) and neighbour discovery (IPv6, 16 bytes), as Linux's
 * neighbour arp_queue. The queue owns a held skb until it leaves or drops. */
void   neighq_hold(netdev_t *dev, const void *addr, int alen, skb_t *skb);
/* the address is known: every packet held for it leaves, oldest first */
void   neighq_flush(netdev_t *dev, const void *addr, int alen, const uint8_t *mac, uint16_t ethertype);
/* the oldest packet held for addr, taken out (the caller frees it), or NULL */
skb_t *neighq_take(netdev_t *dev, const void *addr, int alen);
void   neighq_forget_dev(netdev_t *dev);   /* a device going away: drop what waits on it */
void   neighq_init(void);                  /* the tick that drops what waited too long */

#endif
