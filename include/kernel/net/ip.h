/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef _KERNEL_NET_IP_H
#define _KERNEL_NET_IP_H

#include <kernel/net/net.h>

#define IP_PROTO_ICMP  1
#define IP_PROTO_TCP   6
#define IP_PROTO_UDP   17

typedef struct {
    uint8_t  ver_ihl;
    uint8_t  tos;
    uint16_t tot_len;
    uint16_t id;
    uint16_t frag_off;
    uint8_t  ttl;
    uint8_t  proto;
    uint16_t checksum;
    uint32_t src;
    uint32_t dst;
} __attribute__((packed)) ip_hdr_t;

void ip_rx(netdev_t *dev, skb_t *skb);
/* Prepend IP header and send. skb->data/len = payload on entry. */
int  ip_tx(netdev_t *dev, skb_t *skb, uint32_t dst, uint8_t proto);

/* routing (net.ipv4.ip_forward): a packet not for this machine, its IP header
 * at skb->data; and ICMP errors about a packet, to its source */
void ip_forward(netdev_t *in, skb_t *skb);
void icmp_send_error(netdev_t *in, const ip_hdr_t *iph, uint32_t len, uint8_t type, uint8_t code, uint16_t mtu);

#endif
