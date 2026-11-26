/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef _KERNEL_NET_ICMP_H
#define _KERNEL_NET_ICMP_H

#include <kernel/net/net.h>
#include <kernel/net/ip.h>

#define ICMP_ECHO_REPLY   0
#define ICMP_ECHO_REQUEST 8
#define ICMP_DEST_UNREACH 3

/* An IP packet (its header at ip, len bytes of it) that could not be delivered:
 * the transport that sent it is told err (a TCP connect fails). For ICMP
 * destination unreachable received, and for a neighbour that never answered. */
void ip_report_unreachable(struct net_namespace *ns, const void *ip, uint32_t len, int err);

typedef struct {
    uint8_t  type;
    uint8_t  code;
    uint16_t checksum;
    uint16_t id;
    uint16_t seq;
} __attribute__((packed)) icmp_hdr_t;

void icmp_rx(netdev_t *dev, skb_t *skb, ip_hdr_t *iph);

#endif
