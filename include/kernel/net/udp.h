/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef _KERNEL_NET_UDP_H
#define _KERNEL_NET_UDP_H

#include <kernel/net/net.h>
#include <kernel/net/ip.h>
#include <kernel/net/ipv6.h>

typedef struct {
    uint16_t src_port;
    uint16_t dst_port;
    uint16_t len;
    uint16_t checksum;
} __attribute__((packed)) udp_hdr_t;

void udp_rx(netdev_t *dev, skb_t *skb, ip_hdr_t *iph);
/* src_ip 0: the device's own address */
int  udp_tx(netdev_t *dev, uint32_t src_ip, uint32_t dst_ip, uint16_t src_port,
            uint16_t dst_port, const void *data, uint16_t len);

void udp6_rx(netdev_t *dev, skb_t *skb, ipv6_hdr_t *ip6);
int  udp6_tx(netdev_t *dev, const in6_addr_t *src, const in6_addr_t *dst, uint16_t src_port,
             uint16_t dst_port, const void *data, uint16_t len, int hops, int mcloop);

/* Socket layer hook — called by udp_rx to deliver to a bound socket */
void udp_deliver(uint32_t src_ip, uint16_t src_port, uint16_t dst_port,
                 const void *data, uint16_t len);

#endif
