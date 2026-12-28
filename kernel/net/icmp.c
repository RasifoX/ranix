/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/net/icmp.h>
#include <kernel/net/ip.h>
#include <kernel/net/net.h>
#include <kernel/net/socket.h>
#include <kernel/net/tcp.h>
#include <kernel/lib/string.h>

void ip_report_unreachable(struct net_namespace *ns, const void *ip, uint32_t len, int err)
{
    const ip_hdr_t *iph = ip;
    if (len < sizeof(ip_hdr_t) || (iph->ver_ihl >> 4) != 4) return;
    uint32_t hl = (uint32_t)(iph->ver_ihl & 0xF) * 4;
    if (hl < sizeof(ip_hdr_t) || len < hl + 4) return;   /* the ports: RFC 792 keeps 8 bytes */
    const uint8_t *l4 = (const uint8_t *)ip + hl;
    uint16_t sport = (uint16_t)(l4[0] << 8 | l4[1]), dport = (uint16_t)(l4[2] << 8 | l4[3]);
    if (iph->proto == IP_PROTO_TCP)
        tcp_unreachable(ns, ntohl(iph->src), sport, ntohl(iph->dst), dport, err);
}

/* RFC 1122 4.2.3.9: a destination unreachable ends a connection attempt; the
 * codes as Linux's icmp_err_convert. 0: fragmentation needed, a path MTU matter
 * for TCP, not an error. */
static int unreach_errno(uint8_t code)
{
    switch (code) {
    case 0: case 6: case 9: case 11: return 101;   /* net: ENETUNREACH */
    case 2: return 92;                             /* protocol: ENOPROTOOPT */
    case 3: return 111;                            /* port: ECONNREFUSED */
    case 4: return 0;                              /* fragmentation needed */
    case 5: return 95;                             /* source route failed: EOPNOTSUPP */
    case 7: return 112;                            /* host unknown: EHOSTDOWN */
    default: return 113;                           /* host: EHOSTUNREACH */
    }
}

void icmp_rx(netdev_t *dev, skb_t *skb, ip_hdr_t *iph)
{
    if (skb->len < (uint16_t)sizeof(icmp_hdr_t)) { skb_free(skb); return; }
    icmp_hdr_t *h = (icmp_hdr_t *)skb->data;

    if (h->type == ICMP_DEST_UNREACH) {
        int err = unreach_errno(h->code);
        if (err) ip_report_unreachable(dev->net_ns, skb->data + 8, skb->len - 8u, err);
        skb_free(skb);
        return;
    }

    if (h->type == ICMP_ECHO_REPLY) {
        sock_icmp_deliver(dev->net_ns, ntohl(iph->src), skb->data, skb->len);
        skb_free(skb);
        return;
    }

    if (h->type != ICMP_ECHO_REQUEST) { skb_free(skb); return; }

    h->type     = ICMP_ECHO_REPLY;
    h->checksum = 0;
    h->checksum = inet_cksum(skb->data, skb->len);

    ip_tx_from(dev, skb, ntohl(iph->dst), ntohl(iph->src), IP_PROTO_ICMP);
}
