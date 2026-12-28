/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/net/ip.h>
#include <kernel/net/eth.h>
#include <kernel/net/arp.h>
#include <kernel/net/icmp.h>
#include <kernel/net/udp.h>
#include <kernel/net/tcp.h>
#include <kernel/net/netfilter.h>
#include <kernel/net/route.h>
#include <kernel/net/nat.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/sync.h>
#include <kernel/board.h>
#include <kernel/time.h>
#include <kernel/errno.h>

int net_drop_hit(void);

#define IP_MTU       1500
#define IP_DF        0x4000   /* don't fragment */
#define IP_MF        0x2000   /* more fragments */
#define IP_OFFMASK   0x1fff   /* fragment offset, in 8-byte units */

static uint16_t ip_id;

/* ── reassembly ──────────────────────────────────────────────
 * A small bounded table of in-progress datagrams keyed by (src,dst,id,proto).
 * Each holds a fixed 64KB scratch and a map of which 8-byte blocks arrived;
 * a datagram completes when every byte up to the final (MF=0) fragment is
 * present. Incomplete entries are reaped after IP_REASM_TIMEOUT ticks, and
 * when the table is full the oldest one makes room (Linux evicts the oldest
 * queues past its memory limit rather than refusing new datagrams). */
#define IP_REASM_SLOTS    8
#define IP_REASM_MAX      65535u
#define IP_REASM_TIMEOUT  (30u * TIMER_HZ)   /* 30s reassembly timeout */

#define FQ_HAVE   1   /* the block arrived */
#define FQ_START  2   /* a fragment starts in it */
#define FQ_END    4   /* a fragment ends in it */

void ip_fragq_reset(ip_fragq_t *q)
{
    q->got = 0; q->have_last = 0; q->len = 0;
    if (q->bmap) memset(q->bmap, 0, IP_REASM_MAX / 8 + 1);
}

int ip_fragq_add(ip_fragq_t *q, const uint8_t *frag, uint32_t off, uint32_t flen, int more)
{
    uint32_t end = off + flen;
    if (end == off || end > IP_REASM_MAX) return IP_FRAGQ_KILL;
    if (!more) {
        /* bytes already past this end, or a second, different end */
        if (end < q->len || (q->have_last && end != q->len)) return IP_FRAGQ_KILL;
    } else if (end > q->len && q->have_last) {
        return IP_FRAGQ_KILL;                 /* data past the final fragment */
    }

    uint32_t b0 = off / 8, b1 = (end - 1) / 8, have = 0;
    for (uint32_t b = b0; b <= b1; b++)
        if (q->bmap[b]) have++;
    if (have) {
        /* only an exact repeat of one held fragment is harmless (Linux
         * IPFRAG_DUP); any other overlap drops the datagram (RFC 5722) */
        int dup = have == b1 - b0 + 1 && (q->bmap[b0] & FQ_START) && (q->bmap[b1] & FQ_END);
        for (uint32_t b = b0; dup && b <= b1; b++)
            if ((b != b0 && (q->bmap[b] & FQ_START)) || (b != b1 && (q->bmap[b] & FQ_END)))
                dup = 0;
        return dup ? IP_FRAGQ_DUP : IP_FRAGQ_KILL;
    }

    if (!more) q->have_last = 1;
    if (end > q->len) q->len = end;
    memcpy(q->buf + off, frag, flen);
    for (uint32_t b = b0; b <= b1; b++) q->bmap[b] = FQ_HAVE;
    q->bmap[b0] |= FQ_START;
    q->bmap[b1] |= FQ_END;
    q->got += b1 - b0 + 1;
    return (q->have_last && q->got == (q->len + 7) / 8) ? IP_FRAGQ_DONE : IP_FRAGQ_MORE;
}

typedef struct {
    int      used;
    uint32_t src, dst;
    uint16_t id;
    uint8_t  proto;
    uint64_t deadline;
    ip_fragq_t q;
} ip_reasm_t;

static ip_reasm_t reasm[IP_REASM_SLOTS];
static spinlock_t reasm_lock = SPINLOCK_INIT;

static void reasm_release(ip_reasm_t *r)
{
    r->used = 0;
    ip_fragq_reset(&r->q);
}

static ip_reasm_t *reasm_find(uint32_t src, uint32_t dst, uint16_t id, uint8_t proto, int alloc)
{
    uint64_t now = kernel_ticks;
    ip_reasm_t *free_slot = NULL, *oldest = NULL;
    for (int i = 0; i < IP_REASM_SLOTS; i++) {
        ip_reasm_t *r = &reasm[i];
        if (r->used && now > r->deadline) reasm_release(r);   /* reap stale */
        if (r->used && r->src == src && r->dst == dst && r->id == id && r->proto == proto)
            return r;
        if (!r->used && !free_slot) free_slot = r;
        if (r->used && (!oldest || r->deadline < oldest->deadline)) oldest = r;
    }
    if (!alloc) return NULL;
    if (!free_slot) { free_slot = oldest; reasm_release(oldest); }
    ip_reasm_t *r = free_slot;
    if (!r->q.buf)  r->q.buf  = kmalloc(IP_REASM_MAX);
    if (!r->q.bmap) r->q.bmap = kmalloc(IP_REASM_MAX / 8 + 1);
    if (!r->q.buf || !r->q.bmap) return NULL;
    ip_fragq_reset(&r->q);
    r->used = 1; r->src = src; r->dst = dst; r->id = id; r->proto = proto;
    r->deadline = now + IP_REASM_TIMEOUT;
    return r;
}

int ip_hdr_csum_ok(const ip_hdr_t *iph)
{
    return inet_cksum(iph, (iph->ver_ihl & 0x0f) * 4u) == 0;
}

int ip_l4_csum_ok(const ip_hdr_t *iph, const uint8_t *seg, uint32_t len)
{
    if (iph->proto == IP_PROTO_ICMP) return inet_cksum(seg, len) == 0;
    if (iph->proto != IP_PROTO_TCP && iph->proto != IP_PROTO_UDP) return 1;
    if (iph->proto == IP_PROTO_UDP) {
        if (len < 8) return 0;
        uint32_t ulen = (uint32_t)seg[4] << 8 | seg[5];
        if (ulen < 8 || ulen > len) return 0;
        if (!seg[6] && !seg[7]) return 1;        /* no checksum, allowed over IPv4 */
        len = ulen;
    }
    uint8_t ph[12];
    memcpy(ph, &iph->src, 4);
    memcpy(ph + 4, &iph->dst, 4);
    ph[8] = 0; ph[9] = iph->proto; ph[10] = (uint8_t)(len >> 8); ph[11] = (uint8_t)len;
    return inet_csum_fold(inet_csum_add(inet_csum_add(0, ph, sizeof ph), seg, len)) == 0;
}

/* Deliver a fully reassembled datagram to the transport layer. payload points
 * at the transport header, len is the reassembled payload length. */
static void ip_deliver(netdev_t *dev, ip_hdr_t *iph, const uint8_t *payload, uint32_t len,
                       int looped)
{
    if (!looped && !ip_l4_csum_ok(iph, payload, len)) return;
    if (nf_in_v4(dev, looped, ntohl(iph->src), ntohl(iph->dst), iph->proto, payload, len) == NF_DROP)
        return;
    skb_t *skb = skb_alloc_big(len);
    if (!skb) return;
    memcpy(skb->data, payload, len);
    skb->len = (uint16_t)(len > 0xffff ? 0xffff : len);
    switch (iph->proto) {
    case IP_PROTO_ICMP: icmp_rx(dev, skb, iph); break;
    case IP_PROTO_UDP:  udp_rx(dev, skb, iph);  break;
    case IP_PROTO_TCP:  tcp_rx(dev, skb, iph);  break;
    default:            skb_free(skb); break;
    }
}

/* Add one fragment; on completion deliver and release the slot. */
static void ip_reasm_add(netdev_t *dev, ip_hdr_t *iph, const uint8_t *frag,
                         uint32_t off, uint32_t flen, int more, int looped)
{
    if (off + flen > IP_REASM_MAX) return;   /* malformed/oversized */
    if (more) flen = (off + flen) / 8 * 8 - off;   /* a non-final fragment counts whole
                                                    * 8-byte blocks only (Linux ip_frag_queue) */

    uint64_t f = spin_lock_irq(&reasm_lock);
    ip_reasm_t *r = reasm_find(ntohl(iph->src), ntohl(iph->dst), ntohs(iph->id), iph->proto, 1);
    if (!r) { spin_unlock_irq(&reasm_lock, f); return; }

    int st = ip_fragq_add(&r->q, frag, off, flen, more);
    if (st == IP_FRAGQ_KILL) reasm_release(r);
    if (st != IP_FRAGQ_DONE) { spin_unlock_irq(&reasm_lock, f); return; }

    uint32_t total = r->q.len;
    ip_hdr_t hdr = *iph;
    uint8_t *buf = r->q.buf;
    r->q.buf = NULL;          /* hand the scratch to the delivery path */
    reasm_release(r);
    spin_unlock_irq(&reasm_lock, f);

    hdr.frag_off = 0;
    ip_deliver(dev, &hdr, buf, total, looped);
    kfree(buf);
}

/* May a packet with these addresses have come in through dev? 0.0.0.0 is a source only for
 * a host that has no address yet, so only to the limited broadcast (a DHCP DISCOVER to a
 * server here), and 127/8 only ever comes back from this machine unless route_localnet
 * says otherwise. rp_filter (RFC 3704): 1, an answer to the source would leave through
 * dev; any other, through some device. What is sent to a device without an address,
 * where no route can be, is its DHCP client's offer. */
static int ip_source_ok(netdev_t *dev, uint32_t src, uint32_t dst)
{
    if (!src) return dst == 0xffffffff;
    if (((src >> 24) == 127 || (dst >> 24) == 127) && !net_conf4(dev, IP4_ROUTE_LOCALNET)) return 0;
    int rp = net_conf4(dev, IP4_RP_FILTER);
    if (rp <= 0 || (!dev->ip && dst == 0xffffffff)) return 1;
    uint32_t nexthop;
    netdev_t *out = route4_lookup(dev->net_ns, src, NULL, &nexthop);
    if (!out || out->ip == src || netdev_is_loopback(out)) return 0;   /* nobody's, or our own */
    return rp != 1 || out == dev;
}

void ip_rx(netdev_t *dev, skb_t *skb)
{
    if (skb->len < (uint16_t)sizeof(ip_hdr_t)) { skb_free(skb); return; }
    ip_hdr_t *iph = (ip_hdr_t *)skb->data;

    uint8_t ihl = (iph->ver_ihl & 0x0f) * 4;
    if (ihl < 20 || skb->len < ihl) { skb_free(skb); return; }
    if (!skb->looped && !ip_hdr_csum_ok(iph)) { skb_free(skb); return; }
    /* Ethernet pads a frame to 60 bytes: a bare 40-byte ACK arrives with 6 zero
     * bytes after it, which are not data. Untrimmed they were taken as the
     * first 6 bytes of the stream (servers that send no TCP timestamps, e.g.
     * Microsoft's edge: TLS saw 00 00 00 00 00 "wrong version number"). */
    {
        uint16_t tot = ntohs(iph->tot_len);
        if (tot < ihl || tot > skb->len) { skb_free(skb); return; }
        skb->len = tot;
    }

    if (!skb->looped && !ip_source_ok(dev, ntohl(iph->src), ntohl(iph->dst))) { skb_free(skb); return; }

    /* an answer to a masqueraded flow: back to the inside host it belongs to */
    if (!skb->looped && dev->net_ns && dev->net_ns->ip_forward && nat_in(dev, skb)) {
        ip_forward(dev, skb);
        return;
    }
    uint32_t dst = ntohl(iph->dst);
    if (dst != dev->ip && dst != 0xffffffff && dst != (dev->ip | ~dev->mask) &&
        (dst >> 24) != 127) {   /* 127/8 = loopback, looped back by ip_tx */
        if (!skb->looped && dev->net_ns && dev->net_ns->ip_forward && !net_dev_by_ip_in(dev->net_ns, dst)) {
            ip_forward(dev, skb);   /* a router: on to where the table says */
            return;
        }
        skb_free(skb); return;  /* not for us */
    }
    if (!iph->src && dst != 0xffffffff) { skb_free(skb); return; }   /* looped: the same rule */

    uint16_t fo = ntohs(iph->frag_off);
    if (fo & (IP_MF | IP_OFFMASK)) {
        uint16_t tot = ntohs(iph->tot_len);
        if (tot < ihl || skb->len < tot) { skb_free(skb); return; }
        uint32_t off  = (uint32_t)(fo & IP_OFFMASK) * 8;
        uint32_t flen = (uint32_t)tot - ihl;
        ip_reasm_add(dev, iph, skb->data + ihl, off, flen, (fo & IP_MF) != 0, skb->looped);
        skb_free(skb);
        return;
    }

    ip_hdr_t iph_copy = *iph;    /* save before pull */
    skb_pull(skb, ihl);
    if (!skb->looped && !ip_l4_csum_ok(&iph_copy, skb->data, skb->len)) { skb_free(skb); return; }

    if (nf_in_v4(dev, skb->looped, ntohl(iph_copy.src), ntohl(iph_copy.dst), iph_copy.proto,
                 skb->data, skb->len) == NF_DROP)
    { skb_free(skb); return; }

    switch (iph->proto) {
    case IP_PROTO_ICMP: icmp_rx(dev, skb, &iph_copy); break;
    case IP_PROTO_UDP:  udp_rx(dev, skb, &iph_copy);  break;
    case IP_PROTO_TCP:  tcp_rx(dev, skb, &iph_copy);  break;
    default:            skb_free(skb); break;
    }
}

/* Resolve next-hop MAC and ship one ready frame (IP header already built). */
static int ip_xmit(netdev_t *dev, skb_t *skb, uint32_t dst_ip)
{
    if (dst_ip == dev->ip || (dst_ip >> 24) == 127) {
        eth_hdr_t *eh = (eth_hdr_t *)skb_push(skb, sizeof(eth_hdr_t));
        memcpy(eh->dst, dev->mac, 6);
        memcpy(eh->src, dev->mac, 6);
        eh->type = htons(ETH_P_IP);
        netdev_count_tx(dev, skb->len + skb->burst_hdrs);
        if (skb->burst_n) atomic_fetch_add64(&dev->tx_packets, skb->burst_n - 1u);
        if (net_drop_hit()) { skb_free(skb); return 0; }   /* this is the loopback path */
        netdev_loop(dev, skb);
        return 0;
    }
    if (dev->admin_down) { skb_free(skb); return -ENETDOWN; }
    /* the next hop is the routing table's, among the routes through this
     * device; with none, only the device's own subnet is reachable */
    uint32_t nexthop;
    if (!route4_lookup(dev->net_ns, dst_ip, dev, &nexthop)) {
        if ((dst_ip & dev->mask) != (dev->ip & dev->mask)) { skb_free(skb); return -ENETUNREACH; }
        nexthop = dst_ip;
    }
    uint8_t dst_mac[6];
    if (arp_lookup(dev, nexthop, dst_mac) != 0) { arp_hold(dev, nexthop, skb); return 0; }
    eth_hdr_t *eh = (eth_hdr_t *)skb_push(skb, sizeof(eth_hdr_t));
    memcpy(eh->dst, dst_mac, 6);
    memcpy(eh->src, dev->mac, 6);
    eh->type = htons(ETH_P_IP);
    return netdev_tx(dev, skb);
}

static int ip_xmit(netdev_t *dev, skb_t *skb, uint32_t dst_ip);

/* Cut a forwarded packet (header at pkt, hlen bytes, len in all) into
 * fragments for out: its header on each, offsets and MF set, as RFC 791. */
static void ip_forward_frag(netdev_t *out, const uint8_t *pkt, uint32_t hlen, uint32_t len, uint32_t dst)
{
    const ip_hdr_t *orig = (const ip_hdr_t *)pkt;
    uint16_t fo = ntohs(orig->frag_off);
    uint32_t base = (uint32_t)(fo & IP_OFFMASK) * 8, plen = len - hlen;
    uint32_t maxdata = (netdev_mtu(out) - hlen) & ~7u;
    for (uint32_t off = 0; off < plen; off += maxdata) {
        uint32_t chunk = plen - off < maxdata ? plen - off : maxdata;
        int more = off + chunk < plen || (fo & IP_MF);
        skb_t *f = skb_alloc();
        if (!f) return;
        memcpy(f->data, pkt, hlen);
        memcpy(f->data + hlen, pkt + hlen + off, chunk);
        f->len = (uint16_t)(hlen + chunk);
        ip_hdr_t *h = (ip_hdr_t *)f->data;
        h->tot_len  = htons((uint16_t)(hlen + chunk));
        h->frag_off = htons((uint16_t)(((base + off) / 8) | (more ? IP_MF : 0)));
        h->checksum = 0;
        h->checksum = inet_cksum(h, hlen);
        ip_xmit(out, f, dst);
    }
}

/* ICMP error about the IPv4 packet at iph (RFC 792): type, code and, for
 * "fragmentation needed", the next hop's MTU; the offending header and the
 * first 8 bytes of its data go back to its source. Never about an ICMP
 * error, a broadcast, or a fragment past the first. */
void icmp_send_error(netdev_t *in, const ip_hdr_t *iph, uint32_t len, uint8_t type, uint8_t code, uint16_t mtu)
{
    uint8_t ihl = (iph->ver_ihl & 0x0f) * 4;
    uint32_t src = ntohl(iph->src);
    if (!src || src == 0xffffffffu || (ntohs(iph->frag_off) & IP_OFFMASK)) return;
    if (iph->proto == IP_PROTO_ICMP && len > ihl) {
        uint8_t t = ((const uint8_t *)iph)[ihl];
        if (t != ICMP_ECHO_REQUEST && t != ICMP_ECHO_REPLY) return;
    }
    uint32_t quote = ihl + 8 < len ? ihl + 8u : len;
    skb_t *skb = skb_alloc();
    if (!skb) return;
    icmp_hdr_t *h = (icmp_hdr_t *)skb->data;
    memset(h, 0, sizeof *h);
    h->type = type;
    h->code = code;
    if (mtu) h->seq = htons(mtu);
    memcpy(skb->data + sizeof *h, iph, quote);
    skb->len = (uint16_t)(sizeof *h + quote);
    h->checksum = inet_cksum(skb->data, skb->len);
    ip_tx(in, skb, src, IP_PROTO_ICMP);
}

/* A packet for someone else, net.ipv4.ip_forward on (RFC 1812 5.2/5.3): out
 * through the device the routing table picks, its TTL one less. TTL spent:
 * ICMP time exceeded. No route: net unreachable. Larger than the next link
 * with DF: fragmentation needed and that link's MTU (PMTU discovery);
 * without DF it is cut into fragments. skb->data is the IP header. */
void ip_forward(netdev_t *in, skb_t *skb)
{
    ip_hdr_t *iph = (ip_hdr_t *)skb->data;
    uint32_t dst = ntohl(iph->dst), nexthop;
    if (iph->ttl <= 1) {
        icmp_send_error(in, iph, skb->len, 11, 0, 0);
        skb_free(skb); return;
    }
    netdev_t *out = route4_lookup(in->net_ns, dst, NULL, &nexthop);
    if (!out || out == &in->net_ns->lo) {
        icmp_send_error(in, iph, skb->len, 3, 0, 0);
        skb_free(skb); return;
    }
    if (nat_out(out, skb) < 0) { skb_free(skb); return; }   /* masquerade: no room in the map */
    if (skb->len > netdev_mtu(out)) {
        if (ntohs(iph->frag_off) & IP_DF) {
            icmp_send_error(in, iph, skb->len, 3, 4, (uint16_t)netdev_mtu(out));
            skb_free(skb); return;
        }
        uint8_t ihl = (iph->ver_ihl & 0x0f) * 4;
        iph->ttl--;
        ip_forward_frag(out, skb->data, ihl, skb->len, nexthop);
        skb_free(skb); return;
    }
    iph->ttl--;
    iph->checksum = 0;
    iph->checksum = inet_cksum(iph, (iph->ver_ihl & 0x0f) * 4u);
    (void)nexthop;
    ip_xmit(out, skb, dst);
}

/* Split a payload larger than the MTU into IP fragments. */
static int ip_tx_frag(netdev_t *dev, const uint8_t *payload, uint32_t plen,
                      uint32_t src_ip, uint32_t dst_ip, uint8_t proto)
{
    uint16_t id = htons(ip_id++);
    uint32_t maxdata = (netdev_mtu(dev) - sizeof(ip_hdr_t)) & ~7u;   /* 8-byte aligned */
    int rc = 0;
    for (uint32_t off = 0; off < plen; off += maxdata) {
        uint32_t chunk = plen - off < maxdata ? plen - off : maxdata;
        int more = (off + chunk < plen);
        skb_t *skb = skb_alloc();
        if (!skb) return -ENOMEM;
        memcpy(skb->data, payload + off, chunk);
        skb->len = (uint16_t)chunk;
        ip_hdr_t *iph = (ip_hdr_t *)skb_push(skb, sizeof(ip_hdr_t));
        memset(iph, 0, sizeof(ip_hdr_t));
        iph->ver_ihl  = 0x45;
        iph->tot_len  = htons((uint16_t)(sizeof(ip_hdr_t) + chunk));
        iph->id       = id;
        iph->frag_off = htons((uint16_t)((off / 8) | (more ? IP_MF : 0)));
        iph->ttl      = 64;
        iph->proto    = proto;
        iph->src      = htonl(src_ip);
        iph->dst      = htonl(dst_ip);
        iph->checksum = inet_cksum(iph, sizeof(ip_hdr_t));
        int r = ip_xmit(dev, skb, dst_ip);
        if (r < 0) rc = r;   /* report failure but keep emitting the rest */
    }
    return rc;
}

int ip_tx(netdev_t *dev, skb_t *skb, uint32_t dst_ip, uint8_t proto)
{
    return ip_tx_from(dev, skb, 0, dst_ip, proto);
}

/* From src: the address a socket is bound to, or that a packet we answer was
 * for. None (0), or one that only stands for a group or a whole network, and
 * the device's own address is taken. */
int ip_tx_from(netdev_t *dev, skb_t *skb, uint32_t src, uint32_t dst_ip, uint8_t proto)
{
    if (!src || src >= 0xE0000000u || (dev->mask != 0xffffffffu && src == (dev->ip | ~dev->mask))) src = dev->ip;
    /* a loopback address is nobody's on a wire, unless route_localnet says so: EINVAL, as Linux */
    if ((src >> 24) == 127 && (dst_ip >> 24) != 127 && !net_conf4(dev, IP4_ROUTE_LOCALNET) && !netdev_is_loopback(dev) && !net_local4(dev->net_ns, dst_ip))
    { skb_free(skb); return -EINVAL; }
    if (nf_out_v4(dev, src, dst_ip, proto, skb->data, skb->len) == NF_DROP)
    { skb_free(skb); return -1; }

    if (!skb->burst_n && sizeof(ip_hdr_t) + skb->len > netdev_mtu(dev)) {
        int rc = ip_tx_frag(dev, skb->data, skb->len, src, dst_ip, proto);
        skb_free(skb);
        return rc;
    }

    ip_hdr_t *iph = (ip_hdr_t *)skb_push(skb, sizeof(ip_hdr_t));
    memset(iph, 0, sizeof(ip_hdr_t));
    iph->ver_ihl  = 0x45;
    iph->tot_len  = htons(skb->len);
    iph->id       = htons(ip_id++);
    iph->ttl      = 64;
    iph->proto    = proto;
    iph->src      = htonl(src);
    iph->dst      = htonl(dst_ip);
    iph->checksum = inet_cksum(iph, sizeof(ip_hdr_t));

    return ip_xmit(dev, skb, dst_ip);
}
