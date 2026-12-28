/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/net/ipv6.h>
#include <kernel/net/ip.h>
#include <kernel/net/icmpv6.h>
#include <kernel/net/ndp.h>
#include <kernel/net/socket.h>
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
 * systemd give, with no bound but memory. Here the kernel's own keep their
 * fields on the device and root's go in a table next to them
 * (dev->ip6_conf) that doubles when full and goes when emptied. An open
 * hash over it keeps the per-packet "is this ours" question one probe or
 * two however many there are. */

static spinlock_t ip6_conf_lock = SPINLOCK_INIT;

static int in6_prefix_eq(const in6_addr_t *a, const in6_addr_t *b, unsigned plen)
{
    unsigned bytes = plen / 8, bits = plen % 8;
    if (memcmp(a->s6, b->s6, bytes) != 0) return 0;
    if (!bits) return 1;
    uint8_t m = (uint8_t)(0xff << (8 - bits));
    return (a->s6[bytes] & m) == (b->s6[bytes] & m);
}

/* FNV-1a over the 16 bytes; the table has 2 * cap slots, a power of two */
static uint32_t ip6_conf_slot(const in6_addr_t *a, uint32_t nslots)
{
    uint32_t h = 2166136261u;
    for (int i = 0; i < 16; i++) h = (h ^ a->s6[i]) * 16777619u;
    return h & (nslots - 1);
}

static void ip6_conf_hash_put(netdev_t *dev, uint32_t idx)
{
    uint32_t ns = dev->ip6_conf_cap * 2;
    uint32_t s = ip6_conf_slot(&dev->ip6_conf[idx].addr, ns);
    while (dev->ip6_conf_hash[s]) s = (s + 1) & (ns - 1);
    dev->ip6_conf_hash[s] = idx + 1;
}

static void ip6_conf_rehash(netdev_t *dev)
{
    memset(dev->ip6_conf_hash, 0, dev->ip6_conf_cap * 2 * sizeof(uint32_t));
    for (uint32_t i = 0; i < dev->ip6_conf_n; i++) ip6_conf_hash_put(dev, i);
}

/* under ip6_conf_lock */
static netaddr6_t *ipv6_conf_find(netdev_t *dev, const in6_addr_t *a)
{
    if (!dev->ip6_conf_n) return NULL;
    uint32_t ns = dev->ip6_conf_cap * 2;
    for (uint32_t s = ip6_conf_slot(a, ns); dev->ip6_conf_hash[s]; s = (s + 1) & (ns - 1)) {
        netaddr6_t *c = &dev->ip6_conf[dev->ip6_conf_hash[s] - 1];
        if (in6_eq(&c->addr, a)) return c;
    }
    return NULL;
}

/* under ip6_conf_lock: entry c leaves, the later ones move up a place so the
 * order added stays, as `ip -6 addr` shows it */
static void ipv6_conf_remove(netdev_t *dev, netaddr6_t *c)
{
    uint32_t i = (uint32_t)(c - dev->ip6_conf);
    memmove(c, c + 1, (dev->ip6_conf_n - i - 1) * sizeof(*c));
    dev->ip6_conf_n--;
    ip6_conf_rehash(dev);
}

int ipv6_conf_get(netdev_t *dev, uint32_t i, netaddr6_t *out)
{
    uint64_t f = spin_lock_irq(&ip6_conf_lock);
    int r = i < dev->ip6_conf_n ? 0 : -1;
    if (!r) *out = dev->ip6_conf[i];
    spin_unlock_irq(&ip6_conf_lock, f);
    return r;
}

/* the table goes; only_empty: only if no address came in meanwhile */
static void ipv6_conf_drop(netdev_t *dev, int only_empty)
{
    uint64_t f = spin_lock_irq(&ip6_conf_lock);
    if (only_empty && dev->ip6_conf_n) { spin_unlock_irq(&ip6_conf_lock, f); return; }
    netaddr6_t *t = dev->ip6_conf;
    uint32_t *h = dev->ip6_conf_hash;
    dev->ip6_conf = NULL;
    dev->ip6_conf_hash = NULL;
    dev->ip6_conf_n = dev->ip6_conf_cap = 0;
    spin_unlock_irq(&ip6_conf_lock, f);
    kfree(t);
    kfree(h);
}

void ipv6_conf_free(netdev_t *dev) { ipv6_conf_drop(dev, 0); }

/* Make room for one more: a table twice the size, filled from the old one.
 * The allocation happens outside the lock, so another caller may have grown
 * it meanwhile; then the new one is simply dropped. 0, or -ENOMEM. */
static int ipv6_conf_grow(netdev_t *dev, uint32_t had)
{
    uint32_t cap = had ? had * 2 : 4;
    if (cap < had) return -ENOMEM;
    netaddr6_t *t = kmalloc(cap * sizeof(*t));
    uint32_t *h = kmalloc(cap * 2 * sizeof(*h));
    if (!t || !h) { kfree(t); kfree(h); return -ENOMEM; }
    uint64_t f = spin_lock_irq(&ip6_conf_lock);
    if (dev->ip6_conf_cap == had) {
        if (dev->ip6_conf_n) memcpy(t, dev->ip6_conf, dev->ip6_conf_n * sizeof(*t));
        netaddr6_t *ot = dev->ip6_conf;
        uint32_t *oh = dev->ip6_conf_hash;
        dev->ip6_conf = t;
        dev->ip6_conf_hash = h;
        dev->ip6_conf_cap = cap;
        ip6_conf_rehash(dev);
        t = ot;
        h = oh;
    }
    spin_unlock_irq(&ip6_conf_lock, f);
    kfree(t);
    kfree(h);
    return 0;
}

int ipv6_addr_owned(netdev_t *dev, const in6_addr_t *a)
{
    if (in6_is_unspec(a)) return 0;
    if (in6_eq(a, &dev->ip6_ll) || in6_eq(a, &dev->ip6)) return 1;   /* ::1 is lo's ip6 */
    if (!dev->ip6_conf_n) return 0;
    uint64_t f = spin_lock_irq(&ip6_conf_lock);
    int r = ipv6_conf_find(dev, a) != NULL;
    spin_unlock_irq(&ip6_conf_lock, f);
    return r;
}

netdev_t *ipv6_addr_dev(net_namespace_t *ns, const in6_addr_t *a)
{
    for_each_netdev(d, ns)
        if (ipv6_addr_owned(d, a)) return d;
    return NULL;
}

/* under ip6_conf_lock: the lifetimes and flags a new or replaced entry takes */
static void ipv6_conf_set(netaddr6_t *c, uint8_t plen, uint32_t flags, uint32_t valid, uint32_t pref)
{
    c->plen        = plen;
    c->flags       = flags;
    c->valid_until = valid == 0xffffffffu ? 0 : kernel_ticks + (uint64_t)valid * TIMER_HZ + 1;
    c->pref_until  = pref  == 0xffffffffu ? 0 : kernel_ticks + (uint64_t)pref  * TIMER_HZ + 1;
}

/* Linux's inet6_rtm_newaddr: an address already on the device is EEXIST
 * unless the request says replace (and not exclusive), which updates its
 * prefix length, flags and lifetimes. A valid lifetime of 0, or a preferred
 * one longer than the valid one, is EINVAL. The kernel's own addresses
 * (::1, the link-local, SLAAC's) are not root's to change: replacing one is
 * taken as done. Flags outside what Linux takes from userspace are dropped.
 * There is no count limit, as on Linux: only memory running out (ENOMEM). */
static int addr6_add(netdev_t *dev, const in6_addr_t *a, uint8_t plen, uint32_t flags,
                  uint32_t valid, uint32_t pref, int replace)
{
    if (plen > 128 || in6_is_unspec(a) || in6_is_mcast(a)) return -EINVAL;
    if (!valid || pref > valid) return -EINVAL;
    if (dev->ip6_cnf.disable_ipv6) return -EACCES;   /* as Linux's ipv6_add_addr */
    flags &= IN6_IFA_F_NODAD | IN6_IFA_F_OPTIMISTIC | IN6_IFA_F_HOMEADDRESS |
             IN6_IFA_F_MANAGETEMPADDR | IN6_IFA_F_NOPREFIXROUTE | IN6_IFA_F_MCAUTOJOIN;
    if (in6_eq(a, &dev->ip6_ll) || in6_eq(a, &dev->ip6)) return replace ? 0 : -EEXIST;

    for (;;) {
        uint64_t f = spin_lock_irq(&ip6_conf_lock);
        netaddr6_t *c = ipv6_conf_find(dev, a);
        if (c && !replace) { spin_unlock_irq(&ip6_conf_lock, f); return -EEXIST; }
        if (!c && dev->ip6_conf_n < dev->ip6_conf_cap) {
            c = &dev->ip6_conf[dev->ip6_conf_n];
            memset(c, 0, sizeof(*c));
            c->addr   = *a;
            c->cstamp = kernel_ticks;
            ip6_conf_hash_put(dev, dev->ip6_conf_n++);
        }
        if (c) {
            ipv6_conf_set(c, plen, flags, valid, pref);
            c->noroute = 0;   /* added again: its prefix route with it, as Linux */
            spin_unlock_irq(&ip6_conf_lock, f);
            return 0;
        }
        uint32_t had = dev->ip6_conf_cap;
        spin_unlock_irq(&ip6_conf_lock, f);
        int r = ipv6_conf_grow(dev, had);
        if (r) return r;
    }
}

/* Linux's inet6_addr_del: the address and its prefix length must both match,
 * else EADDRNOTAVAIL. The kernel's own may go as well: SLAAC's comes back with
 * the next Router Advertisement, the link-local when IPv6 is turned off and on
 * again on the device (NetworkManager deletes both and makes its own).
 * Loopback's ::1 stays: the stack reaches it by name, not by the address list.
 * The last of root's takes its table along. */
static int addr6_del(netdev_t *dev, const in6_addr_t *a, uint8_t plen)
{
    uint64_t f = spin_lock_irq(&ip6_conf_lock);
    netaddr6_t *c = ipv6_conf_find(dev, a);
    int r = !c ? 1 : c->plen != plen ? -EADDRNOTAVAIL : 0;
    if (!r) ipv6_conf_remove(dev, c);
    int empty = !r && !dev->ip6_conf_n;
    spin_unlock_irq(&ip6_conf_lock, f);
    if (empty) ipv6_conf_drop(dev, 1);
    if (r <= 0) return r;
    if (dev != &dev->net_ns->lo && !in6_is_unspec(&dev->ip6) && in6_eq(a, &dev->ip6)) {
        if (plen != 64) return -EADDRNOTAVAIL;
        memset(&dev->ip6, 0, sizeof(dev->ip6));
        dev->ip6_valid_until = 0;
        return 0;
    }
    if (dev != &dev->net_ns->lo && !in6_is_unspec(&dev->ip6_ll) && in6_eq(a, &dev->ip6_ll)) {
        if (plen != 64) return -EADDRNOTAVAIL;
        memset(&dev->ip6_ll, 0, sizeof(dev->ip6_ll));
        return 0;
    }
    if (ipv6_addr_owned(dev, a)) return -EOPNOTSUPP;
    return -EADDRNOTAVAIL;
}

/* address a as dev holds it, the kernel's own too: 1, or 0 when it is not there */
static int addr6_get(netdev_t *dev, const in6_addr_t *a, netaddr6_t *out)
{
    uint64_t f = spin_lock_irq(&ip6_conf_lock);
    netaddr6_t *c = ipv6_conf_find(dev, a);
    if (c) *out = *c;
    spin_unlock_irq(&ip6_conf_lock, f);
    if (c) return 1;
    if (!ipv6_addr_owned(dev, a)) return 0;
    memset(out, 0, sizeof(*out));
    out->addr = *a;
    out->plen = dev == &dev->net_ns->lo ? 128 : 64;
    return 1;
}

int ipv6_addr_add(netdev_t *dev, const in6_addr_t *a, uint8_t plen, uint32_t flags,
                  uint32_t valid, uint32_t pref, int replace)
{
    netaddr6_t now;
    int r = addr6_add(dev, a, plen, flags, valid, pref, replace);
    if (r == 0 && addr6_get(dev, a, &now)) netlink_addr6_notify(dev, &now, 0);
    return r;
}

int ipv6_addr_del(netdev_t *dev, const in6_addr_t *a, uint8_t plen)
{
    netaddr6_t was;
    int had = addr6_get(dev, a, &was);
    int r = addr6_del(dev, a, plen);
    if (r == 0 && had) netlink_addr6_notify(dev, &was, 1);
    return r;
}

void ipv6_conf_unroute(netdev_t *dev, const in6_addr_t *net, uint8_t plen)
{
    uint64_t f = spin_lock_irq(&ip6_conf_lock);
    for (uint32_t i = 0; i < dev->ip6_conf_n; i++) {
        netaddr6_t *c = &dev->ip6_conf[i];
        if (c->plen == plen && in6_prefix_eq(&c->addr, net, plen)) c->noroute = 1;
    }
    spin_unlock_irq(&ip6_conf_lock, f);
}

/* All that ended leave in one pass, then are told of: one by one, each with the
 * table moved and hashed anew, many ending together held the network thread. */
void ipv6_addr_expire(netdev_t *dev)
{
    if (!dev->ip6_conf_n) return;
    uint64_t now = kernel_ticks;
    uint32_t n = 0, got = 0, keep = 0;
    uint64_t f = spin_lock_irq(&ip6_conf_lock);
    for (uint32_t i = 0; i < dev->ip6_conf_n; i++)
        if (dev->ip6_conf[i].valid_until && now >= dev->ip6_conf[i].valid_until) n++;
    spin_unlock_irq(&ip6_conf_lock, f);
    if (!n) return;
    netaddr6_t *was = kmalloc((size_t)n * sizeof(*was));   /* none: they go untold */
    f = spin_lock_irq(&ip6_conf_lock);
    for (uint32_t i = 0; i < dev->ip6_conf_n; i++) {
        netaddr6_t *c = &dev->ip6_conf[i];
        if (c->valid_until && now >= c->valid_until && (!was || got < n)) {
            if (was) was[got++] = *c;
            continue;
        }
        if (keep != i) dev->ip6_conf[keep] = *c;
        keep++;
    }
    int changed = keep != dev->ip6_conf_n;
    dev->ip6_conf_n = keep;
    if (changed) ip6_conf_rehash(dev);
    spin_unlock_irq(&ip6_conf_lock, f);
    if (changed && !keep) ipv6_conf_drop(dev, 1);
    for (uint32_t i = 0; i < got; i++) netlink_addr6_notify(dev, &was[i], 1);
    kfree(was);
}

/* Source address: the destination itself when it is ours, else one of the
 * destination's scope (link-local for link-local and multicast ones, global
 * for the rest): the kernel's own first, then root's first that is not
 * deprecated (Linux prefers a non-deprecated address of matching scope, RFC
 * 6724). With none of that scope, any other address; with none at all, ::.
 * The kernel's link-local may be gone: a network manager that makes its own
 * deletes it, and multicast then leaves from root's link-local. */
in6_addr_t ipv6_src_for(netdev_t *dev, const in6_addr_t *dst)
{
    if (ipv6_addr_owned(dev, dst))           return *dst;   /* ::1 too, while lo has it */
    int ll = in6_is_ll(dst) || in6_is_mcast(dst);
    const in6_addr_t *own = ll ? &dev->ip6_ll : &dev->ip6;   /* SLAAC global */
    if (!in6_is_unspec(own)) return *own;
    in6_addr_t src = ll ? dev->ip6 : dev->ip6_ll, best = in6addr_any;
    uint64_t f = spin_lock_irq(&ip6_conf_lock);
    for (uint32_t i = 0; i < dev->ip6_conf_n; i++) {
        netaddr6_t *c = &dev->ip6_conf[i];
        if (in6_eq(&c->addr, &in6addr_loopback) || (c->pref_until && kernel_ticks >= c->pref_until))
            continue;
        if (in6_is_ll(&c->addr) == ll) { best = c->addr; break; }
        if (in6_is_unspec(&src)) src = c->addr;
    }
    spin_unlock_irq(&ip6_conf_lock, f);
    return in6_is_unspec(&best) ? src : best;
}

/* for a socket that has the address *own: that one, while it is ours and can
 * be a source; ::1 only towards an address of this machine */
in6_addr_t ipv6_src_of(netdev_t *dev, const in6_addr_t *own, const in6_addr_t *dst)
{
    if (!in6_is_unspec(own) && !in6_is_mcast(own) && ipv6_addr_dev(dev->net_ns, own) &&
        (!in6_eq(own, &in6addr_loopback) || ipv6_addr_dev(dev->net_ns, dst)))
        return *own;
    return ipv6_src_for(dev, dst);
}

/* Can we reach dst at all? Loopback, multicast and our own addresses always;
 * anything else needs a route through dev (route6.c: on-link prefixes,
 * fe80::/64, a default router, root's). Used by connect()/sendto() to fail
 * fast (EHOSTUNREACH) instead of blocking on a SYN that can never be resolved:
 * this is what lets AF_UNSPEC fall back to IPv4. */
int ipv6_reachable(netdev_t *dev, const in6_addr_t *dst)
{
    if (!dev || dev->ip6_cnf.disable_ipv6) return 0;
    if (in6_eq(dst, &in6addr_loopback)) return net_lo6_reachable(dev->net_ns);   /* lo up with ::1 */
    if (in6_is_mcast(dst)) return 1;
    if (ipv6_addr_owned(dev, dst)) return 1;
    return route6_lookup(dev->net_ns, dst, dev, NULL) != NULL;
}

static int ipv6_for_us(netdev_t *dev, const in6_addr_t *dst)
{
    return in6_eq(dst, &in6addr_loopback) ||
           ipv6_addr_owned(dev, dst)      ||
           in6_is_mcast(dst);
}

int ipv6_l4_csum_ok(const ipv6_hdr_t *ip6, uint8_t nh, const uint8_t *seg, uint32_t len)
{
    if (nh != IP6_NH_ICMPV6 && nh != IP6_NH_UDP && nh != IP6_NH_TCP) return 1;
    if (len > 0xFFFF) return 0;
    if (nh == IP6_NH_UDP) {
        if (len < 8) return 0;
        uint32_t ulen = (uint32_t)seg[4] << 8 | seg[5];
        if (ulen < 8 || ulen > len || (!seg[6] && !seg[7])) return 0;
        len = ulen;
    }
    return ipv6_pseudo_cksum(&ip6->src, &ip6->dst, nh, seg, (uint16_t)len) == 0;
}

/* hand an upper-layer payload (skb->data = transport header) to its protocol;
 * its checksum first, unless it came back from this machine */
static void ipv6_deliver(netdev_t *dev, ipv6_hdr_t *ip6, uint8_t nh, skb_t *skb)
{
    if (!skb->looped && !ipv6_l4_csum_ok(ip6, nh, skb->data, skb->len)) { skb_free(skb); return; }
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
    if (dev->ip6_cnf.disable_ipv6) { skb_free(skb); return; }   /* as Linux's ipv6_rcv */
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

/* Is dev in multicast group g? All-nodes always, the solicited-node group of
 * each address of ours (RFC 4291 2.7.1), and what a socket joined. */
static int ipv6_mc_member(netdev_t *dev, const in6_addr_t *g)
{
    static const uint8_t zero[13];
    if (g->s6[0] == 0xff && (g->s6[1] == 0x01 || g->s6[1] == 0x02) && !memcmp(g->s6 + 2, zero, 13) &&
        g->s6[15] == 1)
        return 1;   /* ff01::1, ff02::1 */
    static const uint8_t solicited[13] = { 0xff, 0x02, 0,0,0,0,0,0,0,0,0, 0x01, 0xff };
    if (!memcmp(g->s6, solicited, 13)) {
        if (!memcmp(dev->ip6_ll.s6 + 13, g->s6 + 13, 3) || !memcmp(dev->ip6.s6 + 13, g->s6 + 13, 3))
            return 1;
        int hit = 0;
        uint64_t f = spin_lock_irq(&ip6_conf_lock);
        for (uint32_t i = 0; i < dev->ip6_conf_n && !hit; i++)
            hit = !memcmp(dev->ip6_conf[i].addr.s6 + 13, g->s6 + 13, 3);
        spin_unlock_irq(&ip6_conf_lock, f);
        if (hit) return 1;
    }
    return sock_mc6_joined(dev->net_ns, net_ifindex(dev), g);
}

/* resolve next-hop link-layer address for an IPv6 header already built, ship
 * it. mcloop: a multicast to a group dev is in comes back to the sockets here
 * as well (a socket's IPV6_MULTICAST_LOOP, on unless turned off; the kernel's
 * own neighbour discovery never asks, as Linux's ndisc socket) */
int ipv6_to_self(netdev_t *dev, const in6_addr_t *dst)
{
    return in6_eq(dst, &in6addr_loopback) || dev == &dev->net_ns->lo || ipv6_addr_owned(dev, dst);
}

static int ipv6_xmit(netdev_t *dev, skb_t *skb, const in6_addr_t *dst, int mcloop)
{
    /* loopback has no neighbours: whatever a route sends through it comes
     * back in (and is dropped there unless it is ours), as Linux's lo */
    if (ipv6_to_self(dev, dst)) {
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
        skb_t *c = mcloop && ipv6_mc_member(dev, dst) ? skb_alloc_big(skb->len) : NULL;
        if (c) {
            memcpy(c->data, skb->data, skb->len);
            c->len = skb->len;
            eth_hdr_t *ch = (eth_hdr_t *)skb_push(c, sizeof(eth_hdr_t));
            memcpy(ch->dst, dmac, 6);
            memcpy(ch->src, dev->mac, 6);
            ch->type = htons(ETH_P_IPV6);
            c->looped = 1;
            netdev_rx_enqueue(dev, c);
        }
    } else {
        in6_addr_t nh = *dst;   /* no route: asked for on the link all the same */
        route6_lookup(dev->net_ns, dst, dev, &nh);
        if (ndp_lookup(dev, &nh, dmac) != 0) { ndp_hold(dev, &nh, skb); return 0; }   /* NS sent; leaves with the NA */
    }
    eth_hdr_t *eh = (eth_hdr_t *)skb_push(skb, sizeof(eth_hdr_t));
    memcpy(eh->dst, dmac, 6);
    memcpy(eh->src, dev->mac, 6);
    eh->type = htons(ETH_P_IPV6);
    return netdev_tx(dev, skb);
}

static uint32_t ip6_frag_id;

/* the hop limit a packet leaves with: 255 for neighbour discovery, which
 * neighbours drop with any other (RFC 4861: else this host is unreachable on
 * the link and every global route dead), the device's hop_limit for unicast
 * (net.ipv6.conf.NAME.hop_limit, as Linux's ip6_dst_hoplimit), 64 for
 * multicast as before */
static uint8_t ipv6_hops(netdev_t *dev, const in6_addr_t *dst, uint8_t next_hdr, const uint8_t *msg, int hops)
{
    if (hops >= 0) return (uint8_t)hops;   /* the socket's, as it chose */
    if (next_hdr == IP6_NH_ICMPV6 && msg[0] >= ICMP6_ROUTER_SOL && msg[0] <= ICMP6_NEIGH_ADV)
        return 255;
    return in6_is_mcast(dst) ? 64 : (uint8_t)dev->ip6_cnf.hop_limit;
}

/* split a payload too large for the MTU into Fragment-header'd IPv6 packets */
static int ipv6_tx_frag(netdev_t *dev, const uint8_t *payload, uint32_t plen,
                        const in6_addr_t *src, const in6_addr_t *dst, uint8_t next_hdr, int hops, int mcloop)
{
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
        ip6->hop_limit    = ipv6_hops(dev, dst, next_hdr, payload, hops);
        ip6->src = *src;
        ip6->dst = *dst;
        int r = ipv6_xmit(dev, skb, dst, mcloop);
        if (r < 0) rc = r;
    }
    return rc;
}

int ipv6_tx(netdev_t *dev, skb_t *skb, const in6_addr_t *dst, uint8_t next_hdr)
{
    return ipv6_tx_opt(dev, skb, dst, next_hdr, -1, 0);
}

int ipv6_tx_opt(netdev_t *dev, skb_t *skb, const in6_addr_t *dst, uint8_t next_hdr, int hops, int mcloop)
{
    in6_addr_t src = ipv6_src_for(dev, dst);
    return ipv6_tx_from(dev, skb, &src, dst, next_hdr, hops, mcloop);
}

int ipv6_tx_from(netdev_t *dev, skb_t *skb, const in6_addr_t *src, const in6_addr_t *dst,
                 uint8_t next_hdr, int hops, int mcloop)
{
    /* IPv6 off on the device: nothing leaves, as Linux's ip6_output */
    if (dev->ip6_cnf.disable_ipv6) { skb_free(skb); return -1; }
    if (nf_out_v6(dev, src, dst, next_hdr, skb->data, skb->len) == NF_DROP)
    { skb_free(skb); return -1; }

    if (!skb->burst_n && sizeof(ipv6_hdr_t) + skb->len > IP6_MTU) {
        int rc = ipv6_tx_frag(dev, skb->data, skb->len, src, dst, next_hdr, hops, mcloop);
        skb_free(skb);
        return rc;
    }

    uint16_t plen = skb->len;
    uint8_t hl = ipv6_hops(dev, dst, next_hdr, skb->data, hops);
    ipv6_hdr_t *ip6 = (ipv6_hdr_t *)skb_push(skb, sizeof(ipv6_hdr_t));
    memset(ip6, 0, sizeof(*ip6));
    ip6->ver_tc_fl[0] = 0x60;          /* version 6, traffic class/flow 0 */
    ip6->payload_len  = htons(plen);
    ip6->next_hdr     = next_hdr;
    ip6->hop_limit    = hl;
    ip6->src = *src;
    ip6->dst = *dst;

    return ipv6_xmit(dev, skb, dst, mcloop);
}
