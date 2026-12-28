/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/net/icmpv6.h>
#include <kernel/net/ipv6.h>
#include <kernel/net/ndp.h>
#include <kernel/net/socket.h>
#include <kernel/lib/string.h>

void icmpv6_rx(netdev_t *dev, skb_t *skb, ipv6_hdr_t *ip6)
{
    if (skb->len < (uint16_t)sizeof(icmp6_hdr_t)) { skb_free(skb); return; }
    icmp6_hdr_t *h = (icmp6_hdr_t *)skb->data;

    /* raw sockets see every message first, as it came, before the kernel
     * answers it in place */
    sock_icmp6_deliver(dev, &ip6->src, &ip6->dst, ip6->hop_limit, skb->data, skb->len);

    if (h->type == ICMP6_ECHO_REPLY) { skb_free(skb); return; }

    if (h->type == ICMP6_ECHO_REQUEST) {
        /* a request to a group is answered from an address of ours */
        in6_addr_t reply_dst = ip6->src;
        in6_addr_t reply_src = in6_is_mcast(&ip6->dst) ? ipv6_src_for(dev, &reply_dst) : ip6->dst;
        h->type     = ICMP6_ECHO_REPLY;
        h->checksum = 0;
        h->checksum = ipv6_pseudo_cksum(&reply_src, &reply_dst,
                                        IP6_NH_ICMPV6, skb->data, skb->len);
        ipv6_tx_from(dev, skb, &reply_src, &reply_dst, IP6_NH_ICMPV6, -1, 0);
        return;
    }

    /* neighbour discovery this machine sent itself and got back (a raw
     * socket's multicast looped to the sockets here) tells the kernel nothing
     * about the link: Linux too ignores its own looped probes, and an RA from
     * an address of its own as a default router */
    if (skb->looped) { skb_free(skb); return; }

    switch (h->type) {
    /* 255 proves it came from this link: a router decrements it (RFC 4861) */
    case ICMP6_NEIGH_SOL: if (ip6->hop_limit != 255) break;
                          ndp_rx_ns(dev, ip6, skb->data, skb->len); break;
    case ICMP6_NEIGH_ADV: if (ip6->hop_limit != 255) break;
                          ndp_rx_na(dev, ip6, skb->data, skb->len); break;
    case ICMP6_ROUTER_ADV: if (ip6->hop_limit != 255) break;
                           ndp_rx_ra(dev, ip6, skb->data, skb->len); break;
    default: break;   /* router solicitation etc. — we are a host, ignore */
    }
    skb_free(skb);
}
