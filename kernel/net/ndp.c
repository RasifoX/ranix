/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/net/socket.h>
#include <kernel/net/ndp.h>
#include <kernel/net/neigh_age.h>
#include <kernel/net/neighq.h>
#include <kernel/net/ipv6.h>
#include <kernel/net/icmpv6.h>
#include <kernel/net/eth.h>
#include <kernel/lib/string.h>
#include <kernel/board.h>
#include <kernel/time.h>
#include <kernel/sync.h>
#include <kernel/kprintf.h>

/* ── neighbour cache ─────────────────────────────────────
 * As Linux's ndisc: an entry is INCOMPLETE from our solicitation until an
 * advertisement answers it. An advertisement never makes an entry, it only
 * completes or refreshes one; solicitations for our addresses and router
 * advertisements may (they come from the host itself, with its address). An
 * entry is its device's: fe80::1 is another router on each. */

#define NDP_CACHE_SIZE 64
#define NDP_INCOMPLETE 1
#define NDP_COMPLETE   2

typedef struct { netdev_t *dev; in6_addr_t ip; uint8_t mac[6]; int state; uint32_t age; neigh_age_t heard; } ndp_entry_t;
static ndp_entry_t ndp_cache[NDP_CACHE_SIZE];
static uint32_t    ndp_clock;
static spinlock_t  ndp_lock = SPINLOCK_INIT;

/* under ndp_lock */
static int ndp_find(const netdev_t *dev, const in6_addr_t *ip)
{
    for (int i = 0; i < NDP_CACHE_SIZE; i++)
        if (ndp_cache[i].state && ndp_cache[i].dev == dev && in6_eq(&ndp_cache[i].ip, ip)) return i;
    return -1;
}

/* under ndp_lock: a free slot, else the least recently used one */
static int ndp_slot(void)
{
    int oldest = 0;
    for (int i = 0; i < NDP_CACHE_SIZE; i++) {
        if (!ndp_cache[i].state) return i;
        if (ndp_cache[i].age < ndp_cache[oldest].age) oldest = i;
    }
    return oldest;
}

/* ip -> mac. create: make the entry when there is none. override: a complete
 * entry takes a different address (an NA without the O flag only confirms).
 * 1 when the entry now holds mac, complete. */
static int ndp_cache_update(netdev_t *dev, const in6_addr_t *ip, const uint8_t *mac, int create, int override)
{
    int done = 0;
    uint64_t f = spin_lock_irq(&ndp_lock);
    int i = ndp_find(dev, ip);
    if (i < 0 && create) {
        i = ndp_slot();
        ndp_cache[i].dev = dev; ndp_cache[i].ip = *ip; ndp_cache[i].state = 0;
    }
    if (i >= 0 && (ndp_cache[i].state != NDP_COMPLETE || override ||
                   !memcmp(ndp_cache[i].mac, mac, 6))) {
        memcpy(ndp_cache[i].mac, mac, 6);
        ndp_cache[i].state = NDP_COMPLETE;
        neigh_seen(&ndp_cache[i].heard);
        ndp_cache[i].age = ++ndp_clock;
        done = 1;
    }
    spin_unlock_irq(&ndp_lock, f);
    return done;
}

/* 0 with mac_out for a complete entry; else an incomplete one is held for
 * the answer and -1 returned. *ask: a question is due, one a second at most;
 * ask NULL: only look */
static int ndp_cache_get(netdev_t *dev, const in6_addr_t *ip, uint8_t *mac_out, int *ask)
{
    uint64_t f = spin_lock_irq(&ndp_lock);
    int i = ndp_find(dev, ip), rc = -1, due = 0;
    int age = ask && i >= 0 && ndp_cache[i].state == NDP_COMPLETE ? neigh_use(&ndp_cache[i].heard) : NEIGH_FRESH;
    if (age == NEIGH_GONE) { ndp_cache[i].state = 0; i = -1; }   /* as one never heard of */
    if (i >= 0 && ndp_cache[i].state == NDP_COMPLETE) {
        memcpy(mac_out, ndp_cache[i].mac, 6);
        ndp_cache[i].age = ++ndp_clock;
        due = age == NEIGH_ASK;
        rc = 0;
    } else if (ask && i >= 0) {
        due = neigh_due(&ndp_cache[i].heard);
    } else if (ask) {
        i = ndp_slot();
        ndp_cache[i].dev = dev; ndp_cache[i].ip = *ip; ndp_cache[i].state = NDP_INCOMPLETE;
        ndp_cache[i].heard = (neigh_age_t){ .asked = kernel_ticks };
        ndp_cache[i].age = ++ndp_clock;
        due = 1;
    }
    if (ask) *ask = due;
    spin_unlock_irq(&ndp_lock, f);
    return rc;
}

/* the answer to a question asked at its address may leave the address out
 * (RFC 4861, 4.4): it is still there */
static void ndp_confirm(const netdev_t *dev, const in6_addr_t *ip)
{
    uint64_t f = spin_lock_irq(&ndp_lock);
    int i = ndp_find(dev, ip);
    if (i >= 0 && ndp_cache[i].state == NDP_COMPLETE) neigh_seen(&ndp_cache[i].heard);
    spin_unlock_irq(&ndp_lock, f);
}

/* dev's carrier went, or dev does: what it learned with it */
void ndp_forget_dev(netdev_t *dev)
{
    uint64_t f = spin_lock_irq(&ndp_lock);
    for (int i = 0; i < NDP_CACHE_SIZE; i++)
        if (ndp_cache[i].dev == dev) { ndp_cache[i].state = 0; ndp_cache[i].dev = NULL; }
    spin_unlock_irq(&ndp_lock, f);
}

/* ── ND option helpers ───────────────────────────────────── */

#define ND_OPT_SLLA  1   /* source link-layer address */
#define ND_OPT_TLLA  2   /* target link-layer address */
#define ND_OPT_PREFIX 3

/* The next option of the given type at or after *pos in [opts, opts+len)
 * that is at least minlen bytes long (header included); return its data
 * (after the 2-byte type/length header) or NULL. A shorter one is skipped, as
 * Linux's addrconf_prefix_rcv ignores a Prefix option under 32 bytes. */
static const uint8_t *nd_next_opt(const uint8_t *opts, uint16_t len, uint8_t want,
                                  uint16_t minlen, uint16_t *pos)
{
    uint16_t off = *pos;
    while (off + 2 <= len) {
        uint8_t t = opts[off];
        uint16_t olen = (uint16_t)opts[off + 1] * 8;   /* length in 8-byte units */
        if (olen == 0 || off + olen > len) break;
        off += olen;
        if (t == want && olen >= minlen) { *pos = off; return opts + off - olen + 2; }
    }
    *pos = len;
    return NULL;
}

/* A link-layer address option: 2-byte header + 6-byte MAC. */
static const uint8_t *nd_find_opt(const uint8_t *opts, uint16_t len, uint8_t want)
{
    uint16_t pos = 0;
    return nd_next_opt(opts, len, want, 8, &pos);
}

/* ── solicitation / advertisement TX ─────────────────────── */

static void ndp_solicited_node(const in6_addr_t *target, in6_addr_t *out)
{
    memset(out, 0, sizeof(*out));
    out->s6[0]  = 0xff; out->s6[1] = 0x02;
    out->s6[11] = 0x01; out->s6[12] = 0xff;
    out->s6[13] = target->s6[13];
    out->s6[14] = target->s6[14];
    out->s6[15] = target->s6[15];
}

/* who has target, to the group of its askers or to itself */
static void ndp_send_ns(netdev_t *dev, const in6_addr_t *target, const in6_addr_t *to)
{
    skb_t *skb = skb_alloc();
    if (!skb) return;
    uint8_t *m = skb->data;
    memset(m, 0, 32);
    m[0] = ICMP6_NEIGH_SOL;          /* type 135 */
    memcpy(m + 8, target->s6, 16);   /* target address */
    m[24] = ND_OPT_SLLA; m[25] = 1;  /* source link-layer addr option */
    memcpy(m + 26, dev->mac, 6);
    skb->len = 32;

    in6_addr_t src = ipv6_src_for(dev, to);
    icmp6_hdr_t *h = (icmp6_hdr_t *)m;
    h->checksum = 0;
    h->checksum = ipv6_pseudo_cksum(&src, to, IP6_NH_ICMPV6, m, skb->len);
    ipv6_tx(dev, skb, to, IP6_NH_ICMPV6);
}

static void ndp_send_na(netdev_t *dev, const in6_addr_t *target, const in6_addr_t *dst)
{
    skb_t *skb = skb_alloc();
    if (!skb) return;
    uint8_t *m = skb->data;
    memset(m, 0, 32);
    m[0] = ICMP6_NEIGH_ADV;          /* type 136 */
    ((icmp6_hdr_t *)m)->rest = htonl(0x60000000);  /* Solicited + Override */
    memcpy(m + 8, target->s6, 16);
    m[24] = ND_OPT_TLLA; m[25] = 1;
    memcpy(m + 26, dev->mac, 6);
    skb->len = 32;

    in6_addr_t src = ipv6_src_for(dev, dst);
    icmp6_hdr_t *h = (icmp6_hdr_t *)m;
    h->checksum = 0;
    h->checksum = ipv6_pseudo_cksum(&src, dst, IP6_NH_ICMPV6, m, skb->len);
    ipv6_tx(dev, skb, dst, IP6_NH_ICMPV6);
}

void ndp_send_rs(netdev_t *dev)
{
    /* As Linux: no solicitation from a device that takes no advertisement,
     * and none before it has a link-local address to send it from (Linux
     * sends it when one is ready). A network manager that makes its own
     * link-local turns the kernel's off and asks the routers itself: the
     * kernel asking first would hand it an address it never wanted. */
    if (!dev->ip6_cnf.accept_ra || dev->ip6_cnf.disable_ipv6) return;
    in6_addr_t all_routers;
    memset(&all_routers, 0, sizeof(all_routers));
    all_routers.s6[0] = 0xff; all_routers.s6[1] = 0x02; all_routers.s6[15] = 0x02;
    in6_addr_t src = ipv6_src_for(dev, &all_routers);
    if (!in6_is_ll(&src)) return;
    skb_t *skb = skb_alloc();
    if (!skb) return;
    uint8_t *m = skb->data;
    memset(m, 0, 16);
    m[0] = ICMP6_ROUTER_SOL;          /* type 133 */
    m[8] = ND_OPT_SLLA; m[9] = 1;
    memcpy(m + 10, dev->mac, 6);
    skb->len = 16;

    icmp6_hdr_t *h = (icmp6_hdr_t *)m;
    h->checksum = 0;
    h->checksum = ipv6_pseudo_cksum(&src, &all_routers, IP6_NH_ICMPV6, m, skb->len);
    ipv6_tx(dev, skb, &all_routers, IP6_NH_ICMPV6);
}

/* ── resolution ──────────────────────────────────────────── */

int ndp_lookup(netdev_t *dev, const in6_addr_t *ip6, uint8_t *mac_out)
{
    int ask;
    if (ndp_cache_get(dev, ip6, mac_out, &ask) == 0) {
        if (ask) ndp_send_ns(dev, ip6, ip6);   /* at the address it had: this finds the entry again */
        return 0;
    }
    if (ask) {
        in6_addr_t sn;
        ndp_solicited_node(ip6, &sn);
        ndp_send_ns(dev, ip6, &sn);
    }
    return -1;
}

/* A packet waits for ip6's address; as arp_hold, the cache is read once more in
 * case the answer came before the packet was in the queue. */
void ndp_hold(netdev_t *dev, const in6_addr_t *ip6, skb_t *skb)
{
    uint8_t mac[6];
    neighq_hold(dev, ip6->s6, 16, skb);
    if (ndp_cache_get(dev, ip6, mac, NULL) == 0) neighq_flush(dev, ip6->s6, 16, mac, ETH_P_IPV6);
}

/* ── message RX ──────────────────────────────────────────── */

void ndp_rx_ns(netdev_t *dev, ipv6_hdr_t *ip6, const void *msg, uint16_t len)
{
    if (len < 24) return;
    const uint8_t *m = msg;
    in6_addr_t target;
    memcpy(target.s6, m + 8, 16);

    /* only a solicitation for one of our addresses is ours to answer, and
     * only its sender is recorded (so the NA and later traffic reach it) */
    if (in6_is_mcast(&target) || !ipv6_addr_owned(dev, &target)) return;
    const uint8_t *slla = nd_find_opt(m + 24, (uint16_t)(len - 24), ND_OPT_SLLA);
    if (slla && !in6_is_unspec(&ip6->src) && !(slla[0] & 1)) {
        if (ndp_cache_update(dev, &ip6->src, slla, 1, 1))
            neighq_flush(dev, ip6->src.s6, 16, slla, ETH_P_IPV6);   /* what waited on it may go now */
    }
    ndp_send_na(dev, &target, &ip6->src);
}

/* As Linux's ndisc_recv_na: a multicast target, or a solicited answer sent to
 * a group, is malformed; one for our own address is another host's (logged);
 * the rest complete an entry we asked about or refresh a known one. */
void ndp_rx_na(netdev_t *dev, ipv6_hdr_t *ip6, const void *msg, uint16_t len)
{
    if (len < 24) return;
    const uint8_t *m = msg;
    in6_addr_t target;
    memcpy(target.s6, m + 8, 16);
    int solicited = m[4] & 0x40, override = m[4] & 0x20;
    if (in6_is_mcast(&target) || (solicited && in6_is_mcast(&ip6->dst))) return;
    const uint8_t *tlla = nd_find_opt(m + 24, (uint16_t)(len - 24), ND_OPT_TLLA);
    if (ipv6_addr_owned(dev, &target)) {
        static uint64_t last;
        if (tlla && memcmp(tlla, dev->mac, 6) &&
            (!last || kernel_ticks >= last + 10ULL * TIMER_HZ)) {
            last = kernel_ticks;
            kprintf(KERN_WARN "ndp: %s: an address of ours is advertised by %02x:%02x:%02x:%02x:%02x:%02x\n",
                    dev->name, tlla[0], tlla[1], tlla[2], tlla[3], tlla[4], tlla[5]);
        }
        return;
    }
    if (!tlla && solicited) ndp_confirm(dev, &target);
    if (tlla && !(tlla[0] & 1)) {
        if (ndp_cache_update(dev, &target, tlla, 0, override))
            neighq_flush(dev, target.s6, 16, tlla, ETH_P_IPV6);   /* what waited on it leaves, in order */
    }
}

/* a lifetime in seconds as a kernel_ticks deadline; all ones is forever (0) */
static uint64_t lifetime_until(uint32_t secs)
{
    if (secs == 0xffffffffu) return 0;
    return kernel_ticks + (uint64_t)secs * TIMER_HZ + 1;
}

void ndp_rx_ra(netdev_t *dev, ipv6_hdr_t *ip6, const void *msg, uint16_t len)
{
    if (len < 16) return;
    if (dev == &dev->net_ns->lo) return;   /* loopback takes no autoconfiguration (Linux) */
    /* accept_ra 0: root (or its network manager, which reads them itself on a
     * raw socket) says the kernel learns nothing from them, as Linux. There is
     * no IPv6 forwarding here, so 1 and 2 mean the same: take them. */
    if (!dev->ip6_cnf.accept_ra || dev->ip6_cnf.disable_ipv6) return;
    if (!in6_is_ll(&ip6->src)) return;    /* a router speaks from its link-local address (RFC 4861 6.1.2) */
    const uint8_t *m = msg;
    uint16_t router_lifetime = ((uint16_t)m[6] << 8) | m[7];

    const uint8_t *opts = m + 16;
    uint16_t       olen = (uint16_t)(len - 16);

    /* SLAAC: form a global address from an advertised /64 prefix + EUI-64.
     * After the 2-byte option header the Prefix option body (32 bytes in all)
     * is: prefix_len, flags, valid(4), preferred(4), reserved(4), prefix(16).
     * As Linux's addrconf_prefix_rcv: only with the A flag, a /64, preferred
     * no longer than valid, and never a link-local or multicast prefix. */
    uint16_t pos = 0;
    const uint8_t *pfx;
    while ((pfx = nd_next_opt(opts, olen, ND_OPT_PREFIX, 32, &pos)) != NULL) {
        uint32_t valid = (uint32_t)pfx[2] << 24 | (uint32_t)pfx[3] << 16 | (uint32_t)pfx[4] << 8 | pfx[5];
        uint32_t pref  = (uint32_t)pfx[6] << 24 | (uint32_t)pfx[7] << 16 | (uint32_t)pfx[8] << 8 | pfx[9];
        const uint8_t *p = pfx + 14;
        if (pfx[0] != 64 || !(pfx[1] & 0x40) || pref > valid) continue;
        if (p[0] == 0xff || (p[0] == 0xfe && (p[1] & 0xc0) == 0x80)) continue;
        in6_addr_t ll;                      /* the EUI-64 from the MAC, as Linux even */
        ipv6_linklocal_from_mac(dev->mac, &ll);   /* when the link-local is gone */
        in6_addr_t g;
        memcpy(g.s6, p, 8);                 /* high 64 bits: the prefix */
        memcpy(g.s6 + 8, ll.s6 + 8, 8);     /* low 64 bits: our EUI-64 */
        if (valid) {
            dev->ip6 = g;
            dev->ip6_valid_until = lifetime_until(valid);
            dev->ip6_slaac_noroute = 0;     /* advertised again: its route too, as Linux */
            netlink_addr6_notify(dev, &(netaddr6_t){ .addr = g, .plen = 64 }, 0);
        } else if (in6_eq(&dev->ip6, &g)) {   /* lifetime 0: the prefix is gone (RFC 4862) */
            memset(&dev->ip6, 0, sizeof(dev->ip6));
            dev->ip6_valid_until = 0;
            netlink_addr6_notify(dev, &(netaddr6_t){ .addr = g, .plen = 64 }, 1);
        }
        break;   /* one global address: the first usable prefix gives it */
    }

    /* default router: the advertisement's source (a link-local address) */
    if (router_lifetime == 0 && dev->ip6_has_router && in6_eq(&dev->ip6_router, &ip6->src)) {
        dev->ip6_has_router = 0;   /* "no longer a default router" (RFC 4861 6.3.4) */
        dev->ip6_router_until = 0;
    }
    if (router_lifetime > 0) {
        dev->ip6_router     = ip6->src;
        dev->ip6_has_router = 1;
        dev->ip6_router_until = lifetime_until(router_lifetime);
        const uint8_t *slla = nd_find_opt(opts, olen, ND_OPT_SLLA);
        if (slla && !(slla[0] & 1) && ndp_cache_update(dev, &ip6->src, slla, 1, 1))
            neighq_flush(dev, ip6->src.s6, 16, slla, ETH_P_IPV6);
    }
}
