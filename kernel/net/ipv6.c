/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/net/ipv6.h>
#include <kernel/net/ip.h>
#include <kernel/net/icmpv6.h>
#include <kernel/net/ndp.h>
#include <kernel/net/udp.h>
#include <kernel/net/tcp.h>
#include <kernel/net/eth.h>
#include <kernel/net/netfilter.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/sync.h>
#include <kernel/board.h>
#include <kernel/time.h>
#include <kernel/errno.h>


#define IP6_MTU  1500

const in6_addr_t in6addr_loopback = {{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1}};
const in6_addr_t in6addr_any      = {{0}};

void ipv6_linklocal_from_mac(const uint8_t mac[6], in6_addr_t *out)
{
    memset(out, 0, sizeof(*out));
    out->s6[0]  = 0xfe; out->s6[1] = 0x80;
    out->s6[8]  = mac[0] ^ 0x02;   /* flip the EUI-64 universal/local bit */
    out->s6[9]  = mac[1];
    out->s6[10] = mac[2];
    out->s6[11] = 0xff;
    out->s6[12] = 0xfe;
    out->s6[13] = mac[3];
    out->s6[14] = mac[4];
    out->s6[15] = mac[5];
}

uint16_t ipv6_pseudo_cksum(const in6_addr_t *src, const in6_addr_t *dst,
                           uint8_t next_hdr, const void *seg, uint16_t seg_len)
{
    uint32_t sum = 0;
    const uint16_t *p = (const uint16_t *)src;
    for (int i = 0; i < 8; i++) sum += p[i];
    p = (const uint16_t *)dst;
    for (int i = 0; i < 8; i++) sum += p[i];
    sum += htons(seg_len);            /* upper-layer length, high 16 bits zero */
    sum += htons((uint16_t)next_hdr); /* 24 zero bits + next-header byte */

    return inet_csum_fold(inet_csum_add(sum, seg, seg_len));
}

/* ── addresses root adds (RTM_NEWADDR) ───────────────────────
 * Linux keeps a device's IPv6 addresses in one list, the kernel's own
 * (link-local, SLAAC, loopback's ::1) beside the ones `ip -6 addr add` and
 * systemd give. Here the kernel's own keep their fields on the device and
 * root's go in a small table next to them (dev->ip6_conf). */

static int in6_prefix_eq(const in6_addr_t *a, const in6_addr_t *b, unsigned plen)
{
    unsigned bytes = plen / 8, bits = plen % 8;
    if (memcmp(a->s6, b->s6, bytes) != 0) return 0;
    if (!bits) return 1;
    uint8_t m = (uint8_t)(0xff << (8 - bits));
    return (a->s6[bytes] & m) == (b->s6[bytes] & m);
}

static netaddr6_t *ipv6_conf_find(netdev_t *dev, const in6_addr_t *a)
{
    for (int i = 0; i < NET_ADDR6_CONF; i++)
        if (dev->ip6_conf[i].used && in6_eq(&dev->ip6_conf[i].addr, a))
            return &dev->ip6_conf[i];
    return NULL;
}

int ipv6_addr_owned(netdev_t *dev, const in6_addr_t *a)
{
    if (in6_is_unspec(a)) return 0;
    if (in6_eq(a, &dev->ip6_ll) || in6_eq(a, &dev->ip6)) return 1;   /* ::1 is lo's ip6 */
    return ipv6_conf_find(dev, a) != NULL;
}

netdev_t *ipv6_addr_dev(net_namespace_t *ns, const in6_addr_t *a)
{
    netdev_t *d;
    for (int i = 0; (d = net_dev_in(ns, i)) != NULL; i++)
        if (ipv6_addr_owned(d, a)) return d;
    return NULL;
}

/* Linux's inet6_rtm_newaddr: an address already on the device is EEXIST
 * unless the request says replace (and not exclusive), which updates its
 * prefix length, flags and lifetimes. A valid lifetime of 0, or a preferred
 * one longer than the valid one, is EINVAL. The kernel's own addresses
 * (::1, the link-local, SLAAC's) are not root's to change: replacing one is
 * taken as done. Flags outside what Linux takes from userspace are dropped. */
int ipv6_addr_add(netdev_t *dev, const in6_addr_t *a, uint8_t plen, uint32_t flags,
                  uint32_t valid, uint32_t pref, int replace)
{
    if (plen > 128 || in6_is_unspec(a) || in6_is_mcast(a)) return -EINVAL;
    if (!valid || pref > valid) return -EINVAL;
    flags &= IN6_IFA_F_NODAD | IN6_IFA_F_OPTIMISTIC | IN6_IFA_F_HOMEADDRESS |
             IN6_IFA_F_MANAGETEMPADDR | IN6_IFA_F_NOPREFIXROUTE | IN6_IFA_F_MCAUTOJOIN;

    netaddr6_t *c = ipv6_conf_find(dev, a);
    if (!c && ipv6_addr_owned(dev, a)) return replace ? 0 : -EEXIST;
    if (c && !replace) return -EEXIST;
    if (!c) {
        for (int i = 0; i < NET_ADDR6_CONF && !c; i++)
            if (!dev->ip6_conf[i].used) c = &dev->ip6_conf[i];
        if (!c) return -ENOSPC;
        memset(c, 0, sizeof(*c));
        c->addr   = *a;
        c->cstamp = kernel_ticks;
    }
    c->plen        = plen;
    c->flags       = flags;
    c->valid_until = valid == 0xffffffffu ? 0 : kernel_ticks + (uint64_t)valid * TIMER_HZ + 1;
    c->pref_until  = pref  == 0xffffffffu ? 0 : kernel_ticks + (uint64_t)pref  * TIMER_HZ + 1;
    c->used        = 1;
    return 0;
}

/* Linux's inet6_addr_del: the address and its prefix length must both match,
 * else EADDRNOTAVAIL. SLAAC's address may go as well (it comes back with the
 * next Router Advertisement); loopback's ::1 and the link-local are part of
 * the device here and stay. */
int ipv6_addr_del(netdev_t *dev, const in6_addr_t *a, uint8_t plen)
{
    netaddr6_t *c = ipv6_conf_find(dev, a);
    if (c) {
        if (c->plen != plen) return -EADDRNOTAVAIL;
        memset(c, 0, sizeof(*c));
        return 0;
    }
    if (dev != &dev->net_ns->lo && !in6_is_unspec(&dev->ip6) && in6_eq(a, &dev->ip6)) {
        if (plen != 64) return -EADDRNOTAVAIL;
        memset(&dev->ip6, 0, sizeof(dev->ip6));
        dev->ip6_valid_until = 0;
        return 0;
    }
    if (ipv6_addr_owned(dev, a)) return -EOPNOTSUPP;
    return -EADDRNOTAVAIL;
}

void ipv6_addr_expire(netdev_t *dev)
{
    for (int i = 0; i < NET_ADDR6_CONF; i++) {
        netaddr6_t *c = &dev->ip6_conf[i];
        if (c->used && c->valid_until && kernel_ticks >= c->valid_until)
            memset(c, 0, sizeof(*c));
    }
}

/* Source address: the destination itself when it is ours, then by scope as
 * before, and root's first usable global when SLAAC gave none (Linux prefers
 * a non-deprecated address of matching scope, RFC 6724). */
in6_addr_t ipv6_src_for(netdev_t *dev, const in6_addr_t *dst)
{
    if (in6_eq(dst, &in6addr_loopback))      return in6addr_loopback;
    if (ipv6_addr_owned(dev, dst))           return *dst;
    if (in6_is_ll(dst) || in6_is_mcast(dst)) return dev->ip6_ll;
    if (!in6_is_unspec(&dev->ip6))           return dev->ip6;   /* SLAAC global */
    for (int i = 0; i < NET_ADDR6_CONF; i++) {
        netaddr6_t *c = &dev->ip6_conf[i];
        if (c->used && !in6_is_ll(&c->addr) && !in6_eq(&c->addr, &in6addr_loopback) &&
            !(c->pref_until && kernel_ticks >= c->pref_until))
            return c->addr;
    }
    return dev->ip6_ll;
}

/* dst on one of our links: SLAAC's /64, or the prefix of an address root
 * added (unless it said noprefixroute, as Linux then adds no route for it) */
static int ipv6_on_link(netdev_t *dev, const in6_addr_t *dst)
{
    if (!in6_is_unspec(&dev->ip6) && memcmp(dst->s6, dev->ip6.s6, 8) == 0) return 1;
    for (int i = 0; i < NET_ADDR6_CONF; i++) {
        netaddr6_t *c = &dev->ip6_conf[i];
        if (c->used && !(c->flags & IN6_IFA_F_NOPREFIXROUTE) && in6_prefix_eq(dst, &c->addr, c->plen))
            return 1;
    }
    return 0;
}

/* Can we reach dst at all? Loopback, link-local, multicast and on-link globals
 * are always reachable; an off-link global needs a default router. Used by
 * connect()/sendto() to fail fast (EHOSTUNREACH) instead of blocking on a SYN
 * that can never be resolved — this is what lets AF_UNSPEC fall back to IPv4. */
int ipv6_reachable(netdev_t *dev, const in6_addr_t *dst)
{
    if (!dev) return 0;
    if (in6_eq(dst, &in6addr_loopback) || in6_is_ll(dst) || in6_is_mcast(dst))
        return 1;
    if (ipv6_addr_owned(dev, dst) || ipv6_on_link(dev, dst)) return 1;
    return dev->ip6_has_router;
}

static int ipv6_for_us(netdev_t *dev, const in6_addr_t *dst)
{
    return in6_eq(dst, &in6addr_loopback) ||
           ipv6_addr_owned(dev, dst)      ||
           in6_is_mcast(dst);
}

/* hand an upper-layer payload (skb->data = transport header) to its protocol */
static void ipv6_deliver(netdev_t *dev, ipv6_hdr_t *ip6, uint8_t nh, skb_t *skb)
{
    if (nf_in_v6(dev, skb->looped, &ip6->src, &ip6->dst, nh, skb->data, skb->len) == NF_DROP)
    { skb_free(skb); return; }
    switch (nh) {
    case IP6_NH_ICMPV6: icmpv6_rx(dev, skb, ip6); break;
    case IP6_NH_UDP:    udp6_rx(dev, skb, ip6);   break;
    case IP6_NH_TCP:    tcp6_rx(dev, skb, ip6);   break;
    default:            skb_free(skb); break;
    }
}

/* ── reassembly ──────────────────────────────────────────
 * Same rules as IPv4 (ip_fragq_add): an overlapping fragment drops the whole
 * datagram (RFC 5722), and a full table makes room by dropping its oldest. */
#define IP6_REASM_SLOTS   8
#define IP6_REASM_MAX     65535u
#define IP6_REASM_TIMEOUT (30u * TIMER_HZ)

typedef struct {
    int        used;
    in6_addr_t src, dst;
    uint32_t   id;
    uint8_t    nh;       /* upper-layer protocol from the first fragment */
    uint64_t   deadline;
    ip_fragq_t q;
} ip6_reasm_t;

static ip6_reasm_t reasm6[IP6_REASM_SLOTS];
static spinlock_t  reasm6_lock = SPINLOCK_INIT;

static void reasm6_release(ip6_reasm_t *r)
{
    r->used = 0;
    ip_fragq_reset(&r->q);
}

static ip6_reasm_t *reasm6_find(const in6_addr_t *src, const in6_addr_t *dst,
                                uint32_t id, int alloc)
{
    uint64_t now = kernel_ticks;
    ip6_reasm_t *fs = NULL, *oldest = NULL;
    for (int i = 0; i < IP6_REASM_SLOTS; i++) {
        ip6_reasm_t *r = &reasm6[i];
        if (r->used && now > r->deadline) reasm6_release(r);
        if (r->used && r->id == id && in6_eq(&r->src, src) && in6_eq(&r->dst, dst))
            return r;
        if (!r->used && !fs) fs = r;
        if (r->used && (!oldest || r->deadline < oldest->deadline)) oldest = r;
    }
    if (!alloc) return NULL;
    if (!fs) { fs = oldest; reasm6_release(oldest); }
    if (!fs->q.buf)  fs->q.buf  = kmalloc(IP6_REASM_MAX);
    if (!fs->q.bmap) fs->q.bmap = kmalloc(IP6_REASM_MAX / 8 + 1);
    if (!fs->q.buf || !fs->q.bmap) return NULL;
    ip_fragq_reset(&fs->q);
    fs->used = 1; fs->src = *src; fs->dst = *dst; fs->id = id;
    fs->deadline = now + IP6_REASM_TIMEOUT;
    return fs;
}

static void ip6_reasm_add6(netdev_t *dev, ipv6_hdr_t *ip6, uint8_t nh, uint32_t id,
                           const uint8_t *frag, uint32_t off, uint32_t flen, int more,
                           int looped)
{
    if (off + flen > IP6_REASM_MAX) return;
    if (more && (flen & 7)) return;   /* a non-final fragment is whole 8-byte blocks (RFC 8200 4.5) */

    uint64_t f = spin_lock_irq(&reasm6_lock);
    ip6_reasm_t *r = reasm6_find(&ip6->src, &ip6->dst, id, 1);
    if (!r) { spin_unlock_irq(&reasm6_lock, f); return; }

    int st = ip_fragq_add(&r->q, frag, off, flen, more);
    if (st == IP_FRAGQ_KILL) reasm6_release(r);
    if ((st == IP_FRAGQ_MORE || st == IP_FRAGQ_DONE) && off == 0) r->nh = nh;
    if (st != IP_FRAGQ_DONE) { spin_unlock_irq(&reasm6_lock, f); return; }

    uint32_t total = r->q.len;
    uint8_t  dnh   = r->nh;
    ipv6_hdr_t hdr = *ip6;
    uint8_t *buf = r->q.buf;
    r->q.buf = NULL;
    reasm6_release(r);
    spin_unlock_irq(&reasm6_lock, f);

    skb_t *skb = skb_alloc_big(total);
    if (skb) {
        memcpy(skb->data, buf, total);
        skb->len = (uint16_t)(total > 0xffff ? 0xffff : total);
        skb->looped = (uint8_t)looped;
        ipv6_deliver(dev, &hdr, dnh, skb);
    }
    kfree(buf);
}

void ipv6_rx(netdev_t *dev, skb_t *skb)
{
    if (skb->len < (uint16_t)sizeof(ipv6_hdr_t)) { skb_free(skb); return; }
    ipv6_hdr_t *ip6 = (ipv6_hdr_t *)skb->data;
    if ((ip6->ver_tc_fl[0] >> 4) != 6) { skb_free(skb); return; }

    uint16_t plen = ntohs(ip6->payload_len);
    if (skb->len < (uint16_t)sizeof(ipv6_hdr_t) + plen) { skb_free(skb); return; }
    if (!ipv6_for_us(dev, &ip6->dst)) { skb_free(skb); return; }
    /* ::1 only ever comes back from this machine (:: stays: DAD probes use it) */
    if (!skb->looped && (in6_eq(&ip6->src, &in6addr_loopback) || in6_eq(&ip6->dst, &in6addr_loopback)))
    { skb_free(skb); return; }

    ipv6_hdr_t ip6_copy = *ip6;
    skb_pull(skb, sizeof(ipv6_hdr_t));
    skb->len = plen;   /* trim any padding the link layer added */

    /* walk past extension headers (hop-by-hop, routing, destination options) to
     * the upper-layer protocol — real IPv6 traffic carries these, and a switch
     * on the fixed next_hdr alone would drop it. Each such header is
     * [next(1)][hdr_ext_len(1)] + payload, total (hdr_ext_len+1)*8 bytes. */
    uint8_t nh = ip6_copy.next_hdr;
    for (;;) {
        if (nh == IP6_NH_HOPOPTS || nh == IP6_NH_ROUTING || nh == IP6_NH_DSTOPTS) {
            if (skb->len < 8) { skb_free(skb); return; }
            uint8_t  next = skb->data[0];
            uint16_t elen = ((uint16_t)skb->data[1] + 1) * 8;
            if (skb->len < elen) { skb_free(skb); return; }
            skb_pull(skb, elen);   /* advances data and reduces len */
            nh = next;
            continue;
        }
        if (nh == IP6_NH_FRAGMENT) {
            if (skb->len < sizeof(ipv6_frag_hdr_t)) { skb_free(skb); return; }
            ipv6_frag_hdr_t fh = *(ipv6_frag_hdr_t *)skb->data;
            skb_pull(skb, sizeof(ipv6_frag_hdr_t));
            uint16_t fo   = ntohs(fh.frag_off);
            uint32_t off  = fo & IP6_FRAG_OFFMASK;
            int      more = fo & IP6_FRAG_MF;
            ip6_reasm_add6(dev, &ip6_copy, fh.next_hdr, ntohl(fh.id),
                           skb->data, off, skb->len, more, skb->looped);
            skb_free(skb);
            return;
        }
        break;
    }

    ipv6_deliver(dev, &ip6_copy, nh, skb);
}

/* resolve next-hop link-layer address for an IPv6 header already built, ship it */
static int ipv6_xmit(netdev_t *dev, skb_t *skb, const in6_addr_t *dst)
{
    if (in6_eq(dst, &in6addr_loopback) || ipv6_addr_owned(dev, dst)) {
        eth_hdr_t *eh = (eth_hdr_t *)skb_push(skb, sizeof(eth_hdr_t));
        memcpy(eh->dst, dev->mac, 6);
        memcpy(eh->src, dev->mac, 6);
        eh->type = htons(ETH_P_IPV6);
        netdev_loop(dev, skb);
        return 0;
    }
    uint8_t dmac[6];
    if (in6_is_mcast(dst)) {
        dmac[0] = 0x33; dmac[1] = 0x33;
        memcpy(dmac + 2, dst->s6 + 12, 4);   /* 33:33 + low 32 bits of the group */
    } else {
        const in6_addr_t *nh = dst;
        if (!in6_is_ll(dst) && !ipv6_on_link(dev, dst) && dev->ip6_has_router)
            nh = &dev->ip6_router;
        if (ndp_lookup(dev, nh, dmac) != 0) { skb_free(skb); return -1; } /* NS sent */
    }
    eth_hdr_t *eh = (eth_hdr_t *)skb_push(skb, sizeof(eth_hdr_t));
    memcpy(eh->dst, dmac, 6);
    memcpy(eh->src, dev->mac, 6);
    eh->type = htons(ETH_P_IPV6);
    return netdev_tx(dev, skb);
}

static uint32_t ip6_frag_id;

/* split a payload too large for the MTU into Fragment-header'd IPv6 packets */
static int ipv6_tx_frag(netdev_t *dev, const uint8_t *payload, uint32_t plen,
                        const in6_addr_t *dst, uint8_t next_hdr)
{
    in6_addr_t src = ipv6_src_for(dev, dst);
    uint32_t id = ++ip6_frag_id;
    uint32_t maxdata = (IP6_MTU - sizeof(ipv6_hdr_t) - sizeof(ipv6_frag_hdr_t)) & ~7u;
    int rc = 0;
    for (uint32_t off = 0; off < plen; off += maxdata) {
        uint32_t chunk = plen - off < maxdata ? plen - off : maxdata;
        int more = (off + chunk < plen);
        skb_t *skb = skb_alloc();
        if (!skb) return -ENOMEM;
        memcpy(skb->data, payload + off, chunk);
        skb->len = (uint16_t)chunk;
        ipv6_frag_hdr_t *fh = (ipv6_frag_hdr_t *)skb_push(skb, sizeof(*fh));
        fh->next_hdr = next_hdr;
        fh->reserved = 0;
        fh->frag_off = htons((uint16_t)(off | (more ? IP6_FRAG_MF : 0)));
        fh->id       = htonl(id);
        uint16_t plen16 = skb->len;
        ipv6_hdr_t *ip6 = (ipv6_hdr_t *)skb_push(skb, sizeof(ipv6_hdr_t));
        memset(ip6, 0, sizeof(*ip6));
        ip6->ver_tc_fl[0] = 0x60;
        ip6->payload_len  = htons(plen16);
        ip6->next_hdr     = IP6_NH_FRAGMENT;
        ip6->hop_limit    = 64;
        ip6->src = src;
        ip6->dst = *dst;
        int r = ipv6_xmit(dev, skb, dst);
        if (r < 0) rc = r;
    }
    return rc;
}

int ipv6_tx(netdev_t *dev, skb_t *skb, const in6_addr_t *dst, uint8_t next_hdr)
{
    in6_addr_t src = ipv6_src_for(dev, dst);
    if (nf_out_v6(dev, &src, dst, next_hdr, skb->data, skb->len) == NF_DROP)
    { skb_free(skb); return -1; }

    if (sizeof(ipv6_hdr_t) + skb->len > IP6_MTU) {
        int rc = ipv6_tx_frag(dev, skb->data, skb->len, dst, next_hdr);
        skb_free(skb);
        return rc;
    }

    uint16_t plen = skb->len;
    /* RFC 4861: neighbours drop discovery messages with any other hop limit, which
     * leaves this host unreachable on the link and every global route dead. */
    int nd = next_hdr == IP6_NH_ICMPV6 && skb->data[0] >= ICMP6_ROUTER_SOL &&
             skb->data[0] <= ICMP6_NEIGH_ADV;
    ipv6_hdr_t *ip6 = (ipv6_hdr_t *)skb_push(skb, sizeof(ipv6_hdr_t));
    memset(ip6, 0, sizeof(*ip6));
    ip6->ver_tc_fl[0] = 0x60;          /* version 6, traffic class/flow 0 */
    ip6->payload_len  = htons(plen);
    ip6->next_hdr     = next_hdr;
    ip6->hop_limit    = nd ? 255 : 64;
    ip6->src = ipv6_src_for(dev, dst);
    ip6->dst = *dst;

    return ipv6_xmit(dev, skb, dst);
}
