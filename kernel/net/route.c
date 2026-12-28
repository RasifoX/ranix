/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── IPv4 routing table ──────────────────────────────────────────────────────
 * Which device a packet leaves through, and which neighbour it is handed to.
 *
 * Each namespace has a table of its own, which grows. Three kinds of entry:
 *   connected  dev's own subnet, from its address and mask (proto kernel)
 *   DHCP       default via the gateway the kernel's DHCP client learned (proto boot)
 *   static     whatever root added with `ip route add` (proto static)
 * The first two are "automatic": they follow the device (route4_sync_dev).
 * Root's routes stay until root deletes them or the device goes down; setting
 * the device up again brings back only the automatic ones, as on Linux.
 *
 * Lookup walks the whole table: the longest matching prefix wins, then the
 * lower metric, then the older entry. That is O(n) per packet, and n is a
 * handful (two per interface plus what root adds), so a trie would only hide
 * the rule. Routes through a device that is down, or has lost its carrier,
 * are passed over: pull the cable and the Wi-Fi route carries the traffic.
 *
 * 127/8 and the host's own addresses are not in the table: they always loop
 * back (ip_xmit), as Linux's local table does.
 * ───────────────────────────────────────────────────────────────────────── */

#include <kernel/net/socket.h>
#include <kernel/net/route.h>
#include <kernel/sync.h>
#include <kernel/errno.h>
#include <kernel/mm/heap.h>
#include <kernel/lib/string.h>

#define RT4_FIRST 8

/* rt4_lock held */
static void remove_at(net_namespace_t *ns, uint32_t i)
{
    ns->rt4_n--;
    memmove(&ns->rt4[i], &ns->rt4[i + 1], (ns->rt4_n - i) * sizeof(route4_t));
}

/* Remove dev's routes: all of them, or (only_auto) just the connected and
 * DHCP ones the kernel made; rt4_lock held. */
static void drop_where(net_namespace_t *ns, netdev_t *dev, int only_auto)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < ns->rt4_n; i++)
        if (ns->rt4[i].dev != dev || (only_auto && !ns->rt4[i].automatic)) ns->rt4[n++] = ns->rt4[i];
    ns->rt4_n = n;
}

/* Index of the route with this dst/mask/metric, or -1; rt4_lock held. An
 * automatic route is only ever the same as its own device's: two devices on
 * one subnet each keep their connected route. */
static int find_same(net_namespace_t *ns, const route4_t *r)
{
    for (uint32_t i = 0; i < ns->rt4_n; i++) {
        const route4_t *t = &ns->rt4[i];
        if (t->dst == (r->dst & r->mask) && t->mask == r->mask && t->metric == r->metric &&
            (!r->automatic || t->dev == r->dev))
            return (int)i;
    }
    return -1;
}

/* rt4_lock held. What is written goes to the end: it is the youngest. */
static int put(net_namespace_t *ns, const route4_t *r, int mode)
{
    int i = find_same(ns, r);
    if (i >= 0 && mode == RT_ADD) return -EEXIST;
    if (i < 0 && mode == RT_CHANGE) return -ENOENT;
    if (i >= 0) {
        remove_at(ns, (uint32_t)i);
    } else if (ns->rt4_n == ns->rt4_cap) {
        uint32_t cap = ns->rt4_cap ? ns->rt4_cap * 2 : RT4_FIRST;
        route4_t *t = kmalloc(cap * sizeof(*t));
        if (!t) return -ENOMEM;
        if (ns->rt4_n) memcpy(t, ns->rt4, ns->rt4_n * sizeof(*t));
        kfree(ns->rt4);
        ns->rt4 = t;
        ns->rt4_cap = cap;
    }
    ns->rt4[ns->rt4_n] = *r;
    ns->rt4[ns->rt4_n++].dst = r->dst & r->mask;
    return 0;
}

static int route4_add(net_namespace_t *ns, const route4_t *r, int mode)
{
    uint64_t f = spin_lock_irq(&ns->rt4_lock);
    int rc = net_routable(r->dev, ns);
    if (!rc) rc = put(ns, r, mode);
    spin_unlock_irq(&ns->rt4_lock, f);
    return rc;
}

int route4_add_user(net_namespace_t *ns, route4_t *r, int onlink, int mode)
{
    if (r->gw) {
        /* the gateway must be on a link of ours: a device's own subnet counts
         * whether or not a cable is in (Linux keeps such a route, "linkdown");
         * only a device root took down does not */
        netdev_t *via = NULL, *d;
        for (int i = 0; (d = net_dev_in(ns, i)) && !via; i++)
            if (d != &ns->lo && !d->admin_down && d->ip && d->ip != r->gw &&
                (!r->dev || d == r->dev) && (r->gw & d->mask) == (d->ip & d->mask))
                via = d;
        if (!via) {   /* or reached by a link route root added by hand */
            uint32_t nh;
            via = route4_lookup(ns, r->gw, r->dev, &nh);
            if (via && (via == &ns->lo || nh != r->gw || via->ip == r->gw)) via = NULL;
        }
        if (!via && !(onlink && r->dev)) return -ENETUNREACH;
        if (!r->dev) r->dev = via;
    }
    if (!r->dev) return -EINVAL;                          /* neither gateway nor device */
    if (r->dev == &ns->lo) return -EOPNOTSUPP;            /* loopback is not routed */
    if (r->src && r->src != r->dev->ip) return -EINVAL;
    if (!r->src) r->src = r->gw ? 0 : r->dev->ip;
    return route4_add(ns, r, mode);
}

int net_addr4_set(netdev_t *d, uint32_t ip, uint32_t mask)
{
    uint32_t old = d->ip, oldmask = d->mask;
    d->ip = ip;
    d->mask = ip ? mask : 0;
    d->static_ip = ip != 0;
    d->renew_tick = 0;   /* no address: the link watcher asks DHCP again */
    int rc = route4_sync_dev(d);
    if (rc) {
        d->ip = d->mask = ip = 0;
        d->static_ip = 0;
        route4_sync_dev(d);
    }
    if (old && (old != ip || oldmask != d->mask)) netlink_addr4_notify(d, old, oldmask, 1);
    if (ip) netlink_addr4_notify(d, ip, d->mask, 0);
    return rc;
}

int route4_del(net_namespace_t *ns, const route4_t *r, route4_t *gone)
{
    int rc = -ESRCH;
    uint64_t f = spin_lock_irq(&ns->rt4_lock);
    for (uint32_t i = 0; i < ns->rt4_n; i++) {
        route4_t *t = &ns->rt4[i];
        if (t->dst != (r->dst & r->mask) || t->mask != r->mask) continue;
        if (r->dev    && t->dev    != r->dev)    continue;
        if (r->gw     && t->gw     != r->gw)     continue;
        if (r->metric && t->metric != r->metric) continue;
        if (r->proto  && t->proto  != r->proto)  continue;
        if (gone) *gone = *t;
        remove_at(ns, i);
        rc = 0;
        break;
    }
    spin_unlock_irq(&ns->rt4_lock, f);
    return rc;
}

int route4_get(net_namespace_t *ns, int n, route4_t *out)
{
    uint64_t f = spin_lock_irq(&ns->rt4_lock);
    int have = n >= 0 && (uint32_t)n < ns->rt4_n;
    if (have) *out = ns->rt4[n];
    spin_unlock_irq(&ns->rt4_lock, f);
    return have ? 0 : -1;
}

int route4_sync_dev(netdev_t *dev)
{
    net_namespace_t *ns = dev->net_ns;
    int rc = 0;
    if (dev == &ns->lo) return 0;   /* loopback is not routed: see above */
    uint64_t f = spin_lock_irq(&ns->rt4_lock);
    drop_where(ns, dev, 1);
    if (dev->ip && !net_routable(dev, ns)) {
        /* the connected route carries the device's metric as well: with two
         * devices on one subnet (cable and Wi-Fi at home) both routes stay,
         * and the one registered first is preferred, as for the default */
        uint32_t metric = RT_DHCP_METRIC_BASE + (uint32_t)net_ifindex(dev);
        route4_t c = { .dst = dev->ip & dev->mask, .mask = dev->mask, .src = dev->ip,
                       .metric = metric, .proto = RT_PROTO_KERNEL, .automatic = 1, .dev = dev };
        rc = put(ns, &c, RT_REPLACE);
        /* a gateway outside the device's own subnet could never be reached */
        if (!rc && dev->gw && (dev->gw & dev->mask) == (dev->ip & dev->mask)) {
            route4_t d = { .gw = dev->gw, .proto = RT_PROTO_BOOT, .automatic = 1, .dev = dev,
                           .metric = metric };
            rc = put(ns, &d, RT_REPLACE);
        }
    }
    spin_unlock_irq(&ns->rt4_lock, f);
    return rc;
}

void route4_forget(net_namespace_t *ns, netdev_t *dev)
{
    uint64_t f = spin_lock_irq(&ns->rt4_lock);
    drop_where(ns, dev, 0);
    spin_unlock_irq(&ns->rt4_lock, f);
}

void route4_flush_dev(netdev_t *dev) { route4_forget(dev->net_ns, dev); }

void route4_free(net_namespace_t *ns)
{
    kfree(ns->rt4);
    ns->rt4 = NULL;
    ns->rt4_n = ns->rt4_cap = 0;
}

netdev_t *route4_lookup(net_namespace_t *ns, uint32_t dst, netdev_t *oif, uint32_t *nexthop)
{
    *nexthop = dst;
    /* the local table: our own addresses, loopback's prefix (see the comment
     * at the top). 127/8 is never routed off a host (RFC 1122): with loopback
     * down or without it, it is unreachable */
    netdev_t *local = net_local4(ns, dst);
    if (local) return local;
    if ((dst >> 24) == 127) return NULL;

    const route4_t *best = NULL;
    netdev_t *out = NULL;
    uint64_t f = spin_lock_irq(&ns->rt4_lock);
    for (uint32_t i = 0; i < ns->rt4_n; i++) {
        const route4_t *r = &ns->rt4[i];
        if (!netdev_usable(r->dev) || (oif && r->dev != oif) || (dst & r->mask) != r->dst) continue;
        /* host-order contiguous masks: a longer prefix is a larger number; of two
         * alike the older one, which comes first */
        if (best && (r->mask < best->mask || (r->mask == best->mask && r->metric >= best->metric))) continue;
        best = r;
    }
    if (best) {
        out = best->dev;
        if (best->gw) *nexthop = best->gw;
    }
    spin_unlock_irq(&ns->rt4_lock, f);

    /* the all-ones broadcast on a socket bound to a device goes out on that
     * link even without a route, as on Linux (DHCP clients rely on it) */
    if (!out && oif && dst == 0xffffffffu && netdev_usable(oif)) out = oif;
    return out;
}
