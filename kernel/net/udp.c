/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/net/udp.h>
#include <kernel/net/ip.h>
#include <kernel/net/ipv6.h>
#include <kernel/net/net.h>
#include <kernel/net/socket.h>
#include <kernel/lib/string.h>
#include <uapi/rescue.h>

int rescue_udp_rx(netdev_t *dev, uint32_t src_ip, uint16_t src_port, const uint8_t *data, uint16_t len);

void udp_rx(netdev_t *dev, skb_t *skb, ip_hdr_t *iph)
{
    if (skb->len < (uint16_t)sizeof(udp_hdr_t)) { skb_free(skb); return; }
    udp_hdr_t *uh = (udp_hdr_t *)skb->data;
    uint16_t dst_port = ntohs(uh->dst_port);
    uint16_t src_port = ntohs(uh->src_port);
    uint16_t payload_len = ntohs(uh->len) - sizeof(udp_hdr_t);

    skb_pull(skb, sizeof(udp_hdr_t));
    if (skb->len < payload_len) { skb_free(skb); return; }
    skb->len = payload_len;

    /* kernel/rescue.c: answered here, in the RX path, so it works with userspace wedged */
    if (dst_port == RESCUE_PORT &&
        rescue_udp_rx(dev, ntohl(iph->src), src_port, skb->data, payload_len)) {
        skb_free(skb);
        return;
    }
    sock_udp_deliver(dev->net_ns, ntohl(iph->src), src_port, dst_port, skb->data, payload_len);
    skb_free(skb);
}

/* The checksum of the datagram at uh, len bytes with its header. A sum of 0 goes
 * out as all ones: 0 says that there is none. */
static uint16_t udp_cksum(uint32_t src, uint32_t dst, const udp_hdr_t *uh, uint32_t len)
{
    uint32_t addr[2] = { htonl(src), htonl(dst) };
    uint16_t rest[2] = { htons(IP_PROTO_UDP), htons((uint16_t)len) };
    uint32_t sum = inet_csum_add(inet_csum_add(0, addr, sizeof addr), rest, sizeof rest);
    uint16_t c = inet_csum_fold(inet_csum_add(sum, uh, len));
    return c ? c : 0xffff;
}

int udp_tx(netdev_t *dev, uint32_t dst_ip, uint16_t src_port,
           uint16_t dst_port, const void *data, uint16_t len)
{
    skb_t *skb = skb_alloc_big((uint32_t)len + sizeof(udp_hdr_t));
    if (!skb) return -1;

    memcpy(skb->data, data, len);
    skb->len = len;

    udp_hdr_t *uh = (udp_hdr_t *)skb_push(skb, sizeof(udp_hdr_t));
    uh->src_port = htons(src_port);
    uh->dst_port = htons(dst_port);
    uh->len      = htons((uint16_t)(sizeof(udp_hdr_t) + len));
    uh->checksum = 0;
    /* what stays in this machine's memory has none (RFC 768 allows it) */
    if (dst_ip != dev->ip && (dst_ip >> 24) != 127) uh->checksum = udp_cksum(dev->ip, dst_ip, uh, skb->len);

    return ip_tx(dev, skb, dst_ip, IP_PROTO_UDP);
}

void udp6_rx(netdev_t *dev, skb_t *skb, ipv6_hdr_t *ip6)
{
    if (skb->len < (uint16_t)sizeof(udp_hdr_t)) { skb_free(skb); return; }
    udp_hdr_t *uh = (udp_hdr_t *)skb->data;
    uint16_t dst_port = ntohs(uh->dst_port);
    uint16_t src_port = ntohs(uh->src_port);
    uint16_t payload_len = ntohs(uh->len) - sizeof(udp_hdr_t);

    skb_pull(skb, sizeof(udp_hdr_t));
    if (skb->len < payload_len) { skb_free(skb); return; }
    skb->len = payload_len;

    sock_udp6_deliver(dev, &ip6->src, &ip6->dst, ip6->hop_limit, src_port, dst_port,
                      skb->data, payload_len);
    skb_free(skb);
}

/* hops: the hop limit, -1 for the device's; mcloop: a datagram to a group
 * also goes to this host's members (IPV6_MULTICAST_LOOP) */
int udp6_tx(netdev_t *dev, const in6_addr_t *dst, uint16_t src_port,
            uint16_t dst_port, const void *data, uint16_t len, int hops, int mcloop)
{
    skb_t *skb = skb_alloc_big((uint32_t)len + sizeof(udp_hdr_t));
    if (!skb) return -1;

    memcpy(skb->data, data, len);
    skb->len = len;

    udp_hdr_t *uh = (udp_hdr_t *)skb_push(skb, sizeof(udp_hdr_t));
    uh->src_port = htons(src_port);
    uh->dst_port = htons(dst_port);
    uh->len      = htons((uint16_t)(sizeof(udp_hdr_t) + len));
    uh->checksum = 0;
    /* the UDP checksum is mandatory over IPv6 */
    in6_addr_t src = ipv6_src_for(dev, dst);
    uint16_t c = ipv6_pseudo_cksum(&src, dst, IP6_NH_UDP, uh, skb->len);
    uh->checksum = c ? c : 0xffff;   /* 0 means "no checksum"; send all-ones instead */

    return ipv6_tx_opt(dev, skb, dst, IP6_NH_UDP, hops, mcloop);
}
