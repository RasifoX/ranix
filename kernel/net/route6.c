/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── IPv6 routes ─────────────────────────────────────────────────────────────
 * Which device an IPv6 packet leaves through, and which neighbour it goes to.
 *
 * Two kinds, as `ip -6 route` shows them on Linux:
 *   the kernel's  made from what a device has: a route per prefix of root's
 *                 addresses (unless it said noprefixroute), the /64 of the
 *                 SLAAC address, fe80::/64 on every link with a kernel
 *                 link-local address (metric 256, proto kernel), and the default via a router that advertised
 *                 itself (metric 1024, proto ra); lo's ::1/128
 *   root's        what RTM_NEWROUTE added: NetworkManager, when it runs IPv6
 *                 itself, deletes the kernel's and adds its own
 * The kernel's are not stored: they follow the device, so an address going
 * takes its route along. Deleting one marks it gone on the device until what
 * made it comes again (the next advertisement, IPv6 off and on, link up), as
 * Linux re-adds them then. Root's are a per-namespace array that doubles
 * when full, with no limit but memory, as on Linux; they go when root deletes
 * them, or with the device's link or IPv6 going down.
 *
 * Lookup: the longest matching prefix, then the lower metric, then the
 * kernel's before root's, then the earlier device. Multicast and the host's
 * own addresses do not need a route (ipv6.c), as Linux's local table.
 * ───────────────────────────────────────────────────────────────────────── */

#include <kernel/net/ipv6.h>
#include <kernel/net/route.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/sync.h>
#include <kernel/errno.h>

static spinlock_t rt6_lock = SPINLOCK_INIT;

static void in6_mask(in6_addr_t *a, unsigned plen)
{
    for (unsigned b = 0; b < 16; b++) {
        unsigned keep = plen > b * 8 ? plen - b * 8 : 0;
        if (keep < 8) a->s6[b] &= (uint8_t)(0xff00 >> keep);
    }
}

static int in6_in_prefix(const in6_addr_t *a, const in6_addr_t *net, unsigned plen)
{
    in6_addr_t m = *a;
    in6_mask(&m, plen);
    return in6_eq(&m, net);
}

static void k_route(route6_t *r, netdev_t *d, int kind, const in6_addr_t *dst, unsigned plen)
{
    memset(r, 0, sizeof(*r));
    r->dst = *dst;
    in6_mask(&r->dst, plen);
    r->plen   = (uint8_t)plen;
    r->dev    = d;
    r->metric = RT6_METRIC_KERNEL;
    r->proto  = RT6_PROTO_KERNEL;
    r->kind   = (uint8_t)kind;
}

/* Call fn on every route of namespace ns, the kernel's of each device in
 * device order, then root's in the order added; stop when fn returns non-zero
 * and return that. No lock is held while fn runs. */
int route6_walk(net_namespace_t *ns, int (*fn)(const route6_t *, void *), void *arg)
{
    route6_t r;
    int rc;
    for_each_netdev(d, ns) {
        if (d->ip6_cnf.disable_ipv6) continue;   /* IPv6 off: no route through it */
        if (d == &ns->lo) {
            if (!in6_is_unspec(&d->ip6)) {
                k_route(&r, d, RT6_K_LO, &d->ip6, 128);
                if ((rc = fn(&r, arg))) return rc;
            }
        }
        netaddr6_t c;
        for (uint32_t k = 0; ipv6_conf_get(d, k, &c) == 0; k++) {
            if ((c.flags & IN6_IFA_F_NOPREFIXROUTE) || c.noroute) continue;
            k_route(&r, d, RT6_K_CONF, &c.addr, c.plen);
            if ((rc = fn(&r, arg))) return rc;
        }
        if (d == &ns->lo) continue;
        if (!in6_is_unspec(&d->ip6) && !d->ip6_slaac_noroute) {
            k_route(&r, d, RT6_K_SLAAC, &d->ip6, 64);
            if ((rc = fn(&r, arg))) return rc;
        }
        /* fe80::/64 is the prefix route of the kernel's link-local address,
         * as on Linux: none while it has none (root deleted it, or set the
         * address generation mode to none and IPv6 off and on, as
         * NetworkManager does before it adds its own) */
        if (!d->ip6_ll_noroute && !in6_is_unspec(&d->ip6_ll)) {
            in6_addr_t ll = {{ 0xfe, 0x80 }};
            k_route(&r, d, RT6_K_LL, &ll, 64);
            if ((rc = fn(&r, arg))) return rc;
        }
        if (d->ip6_has_router) {
            k_route(&r, d, RT6_K_DEFAULT, &in6addr_any, 0);
            r.gw = d->ip6_router;
            r.has_gw = 1;
            r.metric = RT6_METRIC_RA;
            r.proto = RT6_PROTO_RA;
            if ((rc = fn(&r, arg))) return rc;
        }
    }
    for (uint32_t i = 0; ; i++) {
        uint64_t f = spin_lock_irq(&rt6_lock);
        int have = i < ns->rt6_n;
        if (have) r = ns->rt6[i];
        spin_unlock_irq(&rt6_lock, f);
        if (!have) return 0;
        if ((rc = fn(&r, arg))) return rc;
    }
}

typedef struct {
    const in6_addr_t *dst;
    netdev_t *oif;
    route6_t best;
    int found;
} rt6_find_t;

static int rt6_best(const route6_t *r, void *arg)
{
    rt6_find_t *q = arg;
    if (q->oif && r->dev != q->oif) return 0;
    if (r->dev->admin_down) return 0;   /* set down: passed over (a lost carrier is not, as Linux) */
    if (!in6_in_prefix(q->dst, &r->dst, r->plen)) return 0;
    if (q->found && (r->plen < q->best.plen ||
                     (r->plen == q->best.plen && r->metric >= q->best.metric)))
        return 0;
    q->best = *r;
    q->found = 1;
    return 0;
}

netdev_t *route6_lookup(net_namespace_t *ns, const in6_addr_t *dst, netdev_t *oif, in6_addr_t *nexthop)
{
    rt6_find_t q = { .dst = dst, .oif = oif };
    route6_walk(ns, rt6_best, &q);
    if (!q.found) return NULL;
    if (nexthop) *nexthop = q.best.has_gw ? q.best.gw : *dst;
    return q.best.dev;
}

static int rt6_eq(const route6_t *a, const route6_t *b)
{
    return a->plen == b->plen && a->metric == b->metric && a->dev == b->dev &&
           a->has_gw == b->has_gw && a->proto == b->proto &&
           in6_eq(&a->dst, &b->dst) && in6_eq(&a->gw, &b->gw);
}

/* under rt6_lock: root's route at i leaves, the later ones move up */
static void rt6_remove(net_namespace_t *ns, uint32_t i)
{
    memmove(&ns->rt6[i], &ns->rt6[i + 1], (ns->rt6_n - i - 1) * sizeof(route6_t));
    ns->rt6_n--;
}

typedef struct { const route6_t *want; int found; } rt6_same_t;

static int rt6_same(const route6_t *r, void *arg)
{
    rt6_same_t *q = arg;
    const route6_t *w = q->want;
    if (r->plen == w->plen && r->metric == w->metric && r->dev == w->dev && in6_eq(&r->dst, &w->dst))
        return q->found = 1;
    return 0;
}

int route6_add(net_namespace_t *ns, const route6_t *nr, int mode)
{
    route6_t r = *nr;
    in6_mask(&r.dst, r.plen);
    r.kind = RT6_ROOT;
    if (mode == RT_ADD) {   /* the kernel's count too: one of them is EEXIST */
        rt6_same_t q = { &r, 0 };
        route6_walk(ns, rt6_same, &q);
        if (q.found) return -EEXIST;
    }
    for (;;) {
        uint64_t f = spin_lock_irq(&rt6_lock);
        int no = net_routable(r.dev, ns);
        if (no) {
            spin_unlock_irq(&rt6_lock, f);
            return no;
        }
        uint32_t i;
        for (i = 0; i < ns->rt6_n; i++) {
            route6_t *e = &ns->rt6[i];
            if (e->plen == r.plen && e->metric == r.metric && e->dev == r.dev && in6_eq(&e->dst, &r.dst))
                break;
        }
        if (i < ns->rt6_n || mode == RT_CHANGE) {
            int rc = -ENOENT;
            if (i < ns->rt6_n) {
                rc = mode == RT_ADD ? -EEXIST : 0;
                if (!rc) ns->rt6[i] = r;
            }
            spin_unlock_irq(&rt6_lock, f);
            return rc;
        }
        if (ns->rt6_n < ns->rt6_cap) {
            ns->rt6[ns->rt6_n++] = r;
            spin_unlock_irq(&rt6_lock, f);
            return 0;
        }
        uint32_t had = ns->rt6_cap;
        spin_unlock_irq(&rt6_lock, f);
        uint32_t cap = had ? had * 2 : 8;
        if (cap < had) return -ENOMEM;
        route6_t *t = kmalloc(cap * sizeof(*t));
        if (!t) return -ENOMEM;
        f = spin_lock_irq(&rt6_lock);
        if (ns->rt6_cap == had) {   /* else someone grew it meanwhile: ours goes */
            if (ns->rt6_n) memcpy(t, ns->rt6, ns->rt6_n * sizeof(*t));
            route6_t *old = ns->rt6;
            ns->rt6 = t;
            ns->rt6_cap = cap;
            t = old;
        }
        spin_unlock_irq(&rt6_lock, f);
        kfree(t);
    }
}

typedef struct { const route6_t *want; uint32_t root_i; route6_t hit; int found; } rt6_match_t;

static int rt6_match(const route6_t *r, void *arg)
{
    rt6_match_t *q = arg;
    const route6_t *w = q->want;
    if (r->kind == RT6_ROOT) q->root_i++;
    if (r->plen != w->plen || !in6_eq(&r->dst, &w->dst)) return 0;
    if (w->dev && r->dev != w->dev) return 0;
    if (w->has_gw && (!r->has_gw || !in6_eq(&r->gw, &w->gw))) return 0;
    if (w->metric && r->metric != w->metric) return 0;
    if (w->proto && r->proto != w->proto) return 0;
    q->hit = *r;
    return q->found = 1;
}

/* Linux's ip6_route_del: the first route with this prefix that also matches
 * every field given (device, gateway, metric, protocol). The kernel's go as
 * the comment at the top says; lo's ::1 is the stack's own (EOPNOTSUPP). */
int route6_del(net_namespace_t *ns, const route6_t *want, route6_t *gone)
{
    route6_t w = *want;
    in6_mask(&w.dst, w.plen);
    rt6_match_t q = { .want = &w };
    route6_walk(ns, rt6_match, &q);
    if (!q.found) return -ESRCH;
    netdev_t *d = q.hit.dev;
    if (gone) *gone = q.hit;
    switch (q.hit.kind) {
    case RT6_K_LO:      return -EOPNOTSUPP;
    case RT6_K_CONF:    ipv6_conf_unroute(d, &q.hit.dst, q.hit.plen); return 0;
    case RT6_K_SLAAC:   d->ip6_slaac_noroute = 1; return 0;
    case RT6_K_LL:      d->ip6_ll_noroute = 1; return 0;
    case RT6_K_DEFAULT: d->ip6_has_router = 0; d->ip6_router_until = 0; return 0;
    default: break;
    }
    /* root's: the one walked to, if it is still there */
    uint64_t f = spin_lock_irq(&rt6_lock);
    uint32_t i = q.root_i - 1;
    int rc = -ESRCH;
    if (i < ns->rt6_n && rt6_eq(&ns->rt6[i], &q.hit)) {
        rt6_remove(ns, i);
        rc = 0;
    }
    spin_unlock_irq(&rt6_lock, f);
    return rc;
}

void route6_flush_dev(netdev_t *d) { route6_forget(d->net_ns, d); }

void route6_forget(net_namespace_t *ns, netdev_t *d)
{
    uint64_t f = spin_lock_irq(&rt6_lock);
    for (uint32_t i = 0; i < ns->rt6_n; )
        if (ns->rt6[i].dev == d) rt6_remove(ns, i);
        else i++;
    spin_unlock_irq(&rt6_lock, f);
}

void route6_free(net_namespace_t *ns)
{
    uint64_t f = spin_lock_irq(&rt6_lock);
    route6_t *t = ns->rt6;
    ns->rt6 = NULL;
    ns->rt6_n = ns->rt6_cap = 0;
    spin_unlock_irq(&rt6_lock, f);
    kfree(t);
}
