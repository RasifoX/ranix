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
int  ip_tx_from(netdev_t *dev, skb_t *skb, uint32_t src, uint32_t dst, uint8_t proto);   /* src 0: dev's */
/* Checksums of a datagram as it came off the wire, checked before anything
 * reads it, as Linux's ip_rcv_core and its transports do: the IPv4 header's,
 * and the transport's (TCP and UDP over the pseudo-header, UDP's 0 meaning
 * none over IPv4; ICMP over the message). 1 when they add up, 0 also for a
 * UDP length that does not fit. What came back from this machine is not
 * asked (Linux's loopback is CHECKSUM_UNNECESSARY). */
int  ip_hdr_csum_ok(const ip_hdr_t *iph);
int  ip_l4_csum_ok(const ip_hdr_t *iph, const uint8_t *seg, uint32_t len);

/* routing (net.ipv4.ip_forward): a packet not for this machine, its IP header
 * at skb->data; and ICMP errors about a packet, to its source */
void ip_forward(netdev_t *in, skb_t *skb);
void icmp_send_error(netdev_t *in, const ip_hdr_t *iph, uint32_t len, uint8_t type, uint8_t code, uint16_t mtu);

/* One datagram being reassembled (IPv4 and IPv6 share the rules, as Linux's
 * inet_frag_queue_insert): bmap has a byte per 8-byte block, marking which
 * blocks arrived and where each fragment starts and ends. */
typedef struct {
    uint32_t got;        /* distinct 8-byte blocks received */
    int      have_last;  /* the final fragment arrived */
    uint32_t len;        /* end of the furthest fragment: the length once have_last */
    uint8_t *buf;        /* the datagram's bytes, 65535 of them */
    uint8_t *bmap;
} ip_fragq_t;

enum { IP_FRAGQ_MORE, IP_FRAGQ_DONE, IP_FRAGQ_DUP, IP_FRAGQ_KILL };

/* Add the fragment [off, off+flen) to q. off is a multiple of 8, and so is
 * off+flen unless it is the final fragment. Returns IP_FRAGQ_DONE once every
 * byte of the datagram is there, IP_FRAGQ_DUP for an exact repeat of a fragment
 * already held (ignored), IP_FRAGQ_KILL when the fragment overlaps another or
 * disagrees about the datagram's end: the whole datagram is then dropped. */
int ip_fragq_add(ip_fragq_t *q, const uint8_t *frag, uint32_t off, uint32_t flen, int more);
void ip_fragq_reset(ip_fragq_t *q);

#endif
