/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── AF_NETLINK / NETLINK_ROUTE ──────────────────────────────────────────────
 * An rtnetlink view of one namespace's netdevs: enough for `ip a`, `ip r`,
 * `ip link` and getifaddrs(). CAP_NET_ADMIN over the socket's network namespace
 * may also change two things: IPv4 routes (`ip route add|del|replace|change`) and a link's up/down state
 * (`ip link set X up|down`); every other change is refused as unsupported.
 * A request is answered in full during the send, so "dump state" is just
 * datagrams on the socket's receive queue. Of rtnetlink's notifications only
 * IPv6 route changes root makes (RTNLGRP_IPV6_ROUTE) and a device's carrier
 * and up/down changes (RTNLGRP_LINK) are sent, which NetworkManager and
 * `ip monitor` join; the other groups can be joined but nothing is sent on
 * them yet.
 * Replies come from the socket's namespace, not the caller's: an fd that crossed
 * setns() keeps describing the namespace it was opened in.
 *
 * NETLINK_KOBJECT_UEVENT (below, "uevents") carries device events: the kernel
 * multicasts "ACTION@DEVPATH\0KEY=VALUE\0..." to group 1 (kernel/uevent.c),
 * and udevd passes processed devices on between its own sockets, to group 2
 * and to single ports, as on Linux.
 * ───────────────────────────────────────────────────────────────────────── */

#include <kernel/net/socket.h>
#include <kernel/net/net.h>
#include <kernel/net/ipv6.h>
#include <kernel/net/route.h>
#include <kernel/net/bpf.h>
#include <kernel/net/genetlink.h>
#include <kernel/capabilities.h>
#include <kernel/hal.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/proc.h>
#include <kernel/sync.h>
#include <kernel/time.h>
#include <kernel/errno.h>

/* wire format */
typedef struct { uint32_t len; uint16_t type, flags; uint32_t seq, pid; } nl_hdr_t;
typedef struct { uint16_t len, type; } nl_attr_t;
typedef struct { uint8_t family, pad; uint16_t type; int32_t index; uint32_t flags, change; } nl_link_t;
typedef struct { uint8_t family, prefixlen, flags, scope; uint32_t index; } nl_addr_t;
typedef struct {
    uint8_t  family, dst_len, src_len, tos, table, protocol, scope, type;
    uint32_t flags;
} nl_route_t;

#define NLF_REQUEST 0x001
#define NLF_MULTI   0x002
#define NLF_ACK     0x004
#define NLF_CAPPED  0x100       /* our error messages echo only the header */
#define NLF_DUMP    0x300       /* on a GET; on a NEW the same bits mean: */
#define NLF_REPLACE 0x100
#define NLF_EXCL    0x200
#define NLF_CREATE  0x400

#define NLT_ERROR     2
#define NLT_DONE      3
#define NLT_RT_FIRST  16
#define NETLINK_GENERIC_ 16        /* below this is netlink control, never rtnetlink */

#define RTM_NEWLINK   16
#define RTM_GETLINK   18
#define RTM_SETLINK   19
#define RTM_NEWADDR   20
#define RTM_DELADDR   21
#define RTM_GETADDR   22
#define RTM_NEWROUTE  24
#define RTM_DELROUTE  25
#define RTM_GETROUTE  26
#define RTM_KIND_GET  2         /* every rtnetlink type is NEW, DEL, GET, SET in turn */

#define IFLA_ADDRESS    1
#define IFLA_BROADCAST  2
#define IFLA_IFNAME     3
#define IFLA_MTU        4
#define IFLA_QDISC      6
#define IFLA_OPERSTATE 16
#define IFLA_LINKMODE  17
#define IFLA_PERM_ADDRESS 54

#define IFA_ADDRESS   1
#define IFA_LOCAL     2
#define IFA_LABEL     3
#define IFA_BROADCAST 4
#define IFA_CACHEINFO 6
#define IFA_FLAGS     8   /* every address message carries it (systemd-resolved needs it) */

#define RTA_DST      1
#define RTA_OIF      4
#define RTA_GATEWAY  5
#define RTA_PRIORITY 6
#define RTA_PREFSRC  7
#define RTA_TABLE   15
#define RTA_PREF    20

#define RTNLGRP_IPV6_ROUTE 11
#define ICMPV6_ROUTER_PREF_MEDIUM 0

#define IF_UP        0x00001
#define IF_BROADCAST 0x00002
#define IF_LOOPBACK  0x00008
#define IF_RUNNING   0x00040
#define IF_MULTICAST 0x01000
#define IF_LOWER_UP  0x10000
#define OPER_DOWN    2
#define OPER_UP      6
#define ARPHRD_ETHER_    1
#define ARPHRD_LOOPBACK_ 772

#define AF_UNSPEC_  0
#define IFA_F_PERMANENT_ 0x80
#define SCOPE_UNIVERSE   0
#define SCOPE_LINK     253
#define SCOPE_HOST     254
#define TABLE_MAIN     254
#define TABLE_LOCAL    255
#define PROTO_KERNEL     2
#define PROTO_BOOT       3
#define RTN_UNICAST_     1
#define RTN_LOCAL_       2
#define RTM_F_CLONED_ 0x200
#define RTNH_F_ONLINK_   0x04
#define TABLE_UNSPEC     0
#define PROTO_UNSPEC     0
#define RTNH_F_LINKDOWN_ 0x10

#define NL_MSG_MAX  128         /* longest single message built below */
#define NL_RCV_MAX  (256 * 1024)/* reply backlog: past this a request gets ENOBUFS */

typedef struct {
    socket_t *s;
    skb_t    *skb;      /* datagram being filled */
    uint32_t  msg;      /* offset of the message being built */
    uint32_t  seq;
    int       err;
} nl_out_t;

/* ── port ids ────────────────────────────────────────────────────────────── */

/* port ids are per protocol and namespace, as on Linux */
static int nl_pid_taken(socket_t *self, uint32_t pid)   /* gsock_lock held */
{
    for (int i = 0; i < gsock_cap; i++) {
        socket_t *o = gsock[i];
        if (o && o != self && o->domain == AF_NETLINK && o->proto == self->proto &&
            o->net_ns == self->net_ns && o->nl_pid == pid)
            return 1;
    }
    return 0;
}

int netlink_bind(socket_t *s, uint32_t pid, uint32_t groups)
{
    static uint32_t rover = (uint32_t)-4096;   /* for a process's second socket */
    uint32_t want = pid ? pid : (uint32_t)pid_to_user(task_current()->tgid);
    int r = 0;

    uint64_t f = spin_lock_irq(&gsock_lock);
    if (s->nl_pid) {
        if (pid && pid != s->nl_pid) r = -22;
    } else if (pid) {
        if (nl_pid_taken(s, pid)) r = -98;   /* EADDRINUSE */
        else                      s->nl_pid = pid;
    } else {
        while (!want || nl_pid_taken(s, want)) want = rover--;
        s->nl_pid = want;
    }
    if (r == 0) s->nl_groups = groups;
    spin_unlock_irq(&gsock_lock, f);
    return r;
}

/* ── building replies ────────────────────────────────────────────────────── */

/* Receive-queue bound for datagrams nobody asked for (multicast, another
 * port's sends): the socket's SO_RCVBUF within these limits. Past it a
 * datagram is dropped and the next receive says ENOBUFS, as Linux's overrun. */
#define NL_RCVBUF_MIN  (64 * 1024)
#define NL_RCVBUF_MAX  (1024 * 1024)

/* Queue one datagram on s, through its socket filter. 0 when queued or
 * filtered out; -ENOBUFS when it did not fit (bounded: the overrun case).
 * The skb is the queue's or freed either way. */
static int nl_queue(socket_t *s, skb_t *skb, int bounded)
{
    if (sock_charge_skb(s, skb) != 0) {
        skb_free(skb);
        if (bounded) { s->so_error = ENOBUFS; sock_notify(s); }
        return -ENOBUFS;
    }
    uint64_t f = spin_lock_irq(&s->recv_lock);
    if (s->filter) {
        bpf_ctx_t c = { .mac = skb->data, .net = skb->data };
        uint32_t keep = bpf_run(s->filter, skb->data, skb->len, &c);
        if (keep == 0) { spin_unlock_irq(&s->recv_lock, f); skb_free(skb); return 0; }
        if (keep < skb->len) skb->len = (uint16_t)keep;
    }
    if (bounded) {
        uint32_t lim = s->so_rcvbuf;
        if (lim < NL_RCVBUF_MIN) lim = NL_RCVBUF_MIN;
        if (lim > NL_RCVBUF_MAX) lim = NL_RCVBUF_MAX;
        if (s->rcv_buffered + skb->len > lim) {
            s->so_error = ENOBUFS;
            spin_unlock_irq(&s->recv_lock, f);
            skb_free(skb);
            sock_notify(s);
            return -ENOBUFS;
        }
    }
    skb->next = NULL;
    if (s->recv_tail) s->recv_tail->next = skb;
    else              s->recv_head = skb;
    s->recv_tail = skb;
    s->rcv_buffered += skb->len;
    process_t *w = s->recv_waiter;
    s->recv_waiter = NULL;
    spin_unlock_irq(&s->recv_lock, f);
    if (w) task_wake(w);
    sock_ready(s, POLLIN_SET);
    return 0;
}

static void nl_flush(nl_out_t *o)
{
    skb_t *skb = o->skb;
    if (!skb) return;
    o->skb = NULL;
    if (nl_queue(o->s, skb, 0) != 0) o->err = -105; /* ENOBUFS */
}

/* appended 4-byte padded, as every netlink object is */
static void nl_put(nl_out_t *o, const void *data, uint32_t n)
{
    uint32_t padded = (n + 3) & ~3u;
    if (!o->skb) return;
    if (o->skb->len + padded > SKB_DATA_MAX) { o->err = -105; return; }
    memcpy(o->skb->data + o->skb->len, data, n);
    memset(o->skb->data + o->skb->len + n, 0, padded - n);
    o->skb->len = (uint16_t)(o->skb->len + padded);
}

static void nl_begin(nl_out_t *o, uint16_t type, uint16_t flags)
{
    if (o->skb && o->skb->len + NL_MSG_MAX > SKB_DATA_MAX) nl_flush(o);
    if (!o->skb) {
        o->skb = skb_alloc();
        if (!o->skb) { o->err = -12; return; }
    }
    o->msg = o->skb->len;
    nl_hdr_t h = { 0, type, flags, o->seq, o->s ? o->s->nl_pid : 0 };   /* no socket: the kernel's own */
    nl_put(o, &h, sizeof(h));
}

static void nl_end(nl_out_t *o)
{
    if (o->skb) ((nl_hdr_t *)(o->skb->data + o->msg))->len = o->skb->len - o->msg;
}

static void nl_attr(nl_out_t *o, uint16_t type, const void *data, uint16_t n)
{
    nl_attr_t a = { (uint16_t)(sizeof(a) + n), type };
    nl_put(o, &a, sizeof(a));
    nl_put(o, data, n);
}

static void nl_attr_u32(nl_out_t *o, uint16_t type, uint32_t v) { nl_attr(o, type, &v, 4); }

/* netdev addresses are host order; the wire wants network order */
static void nl_attr_ip(nl_out_t *o, uint16_t type, uint32_t ip)
{
    uint32_t be = htonl(ip);
    nl_attr(o, type, &be, 4);
}

static void nl_ack(nl_out_t *o, const nl_hdr_t *req, int err)
{
    nl_begin(o, NLT_ERROR, NLF_CAPPED);
    nl_put(o, &err, sizeof(err));
    nl_put(o, req, sizeof(*req));
    nl_end(o);
}

static void nl_done(nl_out_t *o)
{
    int zero = 0;
    nl_begin(o, NLT_DONE, NLF_MULTI);
    nl_put(o, &zero, sizeof(zero));
    nl_end(o);
}

/* ── netdev → messages ───────────────────────────────────────────────────── */

static int dev_is_lo(const netdev_t *d) { return d == &d->net_ns->lo; }
static int dev_up(const netdev_t *d)    { return netdev_usable(d); }   /* carrier, running */

static uint8_t mask_prefix(uint32_t mask)
{
    uint8_t n = 0;
    while (mask & 0x80000000u) { n++; mask <<= 1; }
    return n;
}

static void nl_link(nl_out_t *o, netdev_t *d, int ifindex, uint16_t flags)
{
    static const uint8_t bcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    int lo = dev_is_lo(d), up = dev_up(d);

    nl_link_t m = { 0 };
    m.type   = lo ? ARPHRD_LOOPBACK_ : ARPHRD_ETHER_;
    m.index  = ifindex;
    m.flags  = (d->admin_down ? 0 : IF_UP) | (lo ? IF_LOOPBACK : IF_BROADCAST | IF_MULTICAST);
    if (up) m.flags |= IF_RUNNING | IF_LOWER_UP;
    m.change = 0xffffffffu;

    nl_begin(o, RTM_NEWLINK, flags);
    nl_put(o, &m, sizeof(m));
    nl_attr(o, IFLA_IFNAME, d->name, (uint16_t)(strlen(d->name) + 1));
    nl_attr_u32(o, IFLA_MTU, netdev_mtu(d));
    nl_attr(o, IFLA_QDISC, "noqueue", 8);
    uint8_t op = !up ? OPER_DOWN : lo ? 0 /* unknown, as Linux: it has no carrier */ : OPER_UP, mode = 0;
    nl_attr(o, IFLA_OPERSTATE, &op, 1);
    nl_attr(o, IFLA_LINKMODE, &mode, 1);
    nl_attr(o, IFLA_ADDRESS, d->mac, 6);
    /* the hardware's own, which netplan and systemd's .link files find a card by */
    static const uint8_t none[6];
    if (memcmp(d->perm_mac, none, 6)) nl_attr(o, IFLA_PERM_ADDRESS, d->perm_mac, 6);
    if (lo) nl_attr(o, IFLA_BROADCAST, d->mac, 6);
    else    nl_attr(o, IFLA_BROADCAST, bcast, 6);
    nl_end(o);
}

/* What Linux puts at the end of every address: its lifetimes (seconds left,
 * all ones for forever; then when it was made and last changed, in hundredths
 * of a second since boot) and its flags in full (the header's byte holds only
 * the low eight) */
static void nl_addr_tail_ci(nl_out_t *o, uint32_t flags, uint32_t pref, uint32_t valid, uint32_t stamp)
{
    const uint32_t ci[4] = { pref, valid, stamp, stamp };   /* preferred, valid, cstamp, tstamp */
    nl_attr(o, IFA_CACHEINFO, ci, sizeof ci);
    nl_attr_u32(o, IFA_FLAGS, flags);
}

static void nl_addr_tail(nl_out_t *o)
{
    nl_addr_tail_ci(o, IFA_F_PERMANENT_, 0xFFFFFFFFu, 0xFFFFFFFFu, 0);
}

static void nl_addr4(nl_out_t *o, netdev_t *d, int ifindex)
{
    nl_addr_t m = { AF_INET, mask_prefix(d->mask), IFA_F_PERMANENT_, SCOPE_UNIVERSE,
                    (uint32_t)ifindex };
    if (dev_is_lo(d)) m.scope = SCOPE_HOST;
    nl_begin(o, RTM_NEWADDR, NLF_MULTI);
    nl_put(o, &m, sizeof(m));
    nl_attr_ip(o, IFA_ADDRESS, d->ip);
    nl_attr_ip(o, IFA_LOCAL, d->ip);
    if (!dev_is_lo(d)) nl_attr_ip(o, IFA_BROADCAST, d->ip | ~d->mask);
    nl_attr(o, IFA_LABEL, d->name, (uint16_t)(strlen(d->name) + 1));
    nl_addr_tail(o);
    nl_end(o);
}

static void nl_addr6(nl_out_t *o, const in6_addr_t *a, uint8_t prefix, uint8_t scope, int ifindex)
{
    nl_addr_t m = { AF_INET6, prefix, IFA_F_PERMANENT_, scope, (uint32_t)ifindex };
    nl_begin(o, RTM_NEWADDR, NLF_MULTI);
    nl_put(o, &m, sizeof(m));
    nl_attr(o, IFA_ADDRESS, a, 16);
    nl_addr_tail(o);
    nl_end(o);
}

static uint8_t nl_scope6(const in6_addr_t *a)
{
    if (in6_eq(a, &in6addr_loopback)) return SCOPE_HOST;
    return in6_is_ll(a) ? SCOPE_LINK : SCOPE_UNIVERSE;
}

/* seconds left until a kernel_ticks deadline, all ones for none (0) */
static uint32_t nl_left(uint64_t until)
{
    if (!until) return 0xFFFFFFFFu;
    return until > kernel_ticks ? (uint32_t)((until - kernel_ticks) / TIMER_HZ) : 0;
}

/* an address root added: permanent when its valid lifetime is forever, as on
 * Linux; deprecated once its preferred one has run out */
static void nl_addr6_conf(nl_out_t *o, const netaddr6_t *c, int ifindex)
{
    uint32_t flags = c->flags;
    if (!c->valid_until) flags |= IFA_F_PERMANENT_;
    if (c->pref_until && kernel_ticks >= c->pref_until) flags |= IN6_IFA_F_DEPRECATED;
    nl_addr_t m = { AF_INET6, c->plen, (uint8_t)flags, nl_scope6(&c->addr), (uint32_t)ifindex };
    nl_begin(o, RTM_NEWADDR, NLF_MULTI);
    nl_put(o, &m, sizeof(m));
    nl_attr(o, IFA_ADDRESS, &c->addr, 16);
    nl_addr_tail_ci(o, flags, nl_left(c->pref_until), nl_left(c->valid_until),
                    (uint32_t)(c->cstamp * 100 / TIMER_HZ));
    nl_end(o);
}

static void nl_dump_addrs(nl_out_t *o, netdev_t *d, int ifindex, int family)
{
    int lo = dev_is_lo(d);
    if (family != AF_INET6 && d->ip)
        nl_addr4(o, d, ifindex);
    if (family == AF_INET) return;
    if (lo) {
        if (!in6_is_unspec(&d->ip6))   /* gone while IPv6 is off on it */
            nl_addr6(o, &d->ip6, 128, SCOPE_HOST, ifindex);
    } else {
        if (!in6_is_unspec(&d->ip6))
            nl_addr6(o, &d->ip6, 64, SCOPE_UNIVERSE, ifindex);
        if (!in6_is_unspec(&d->ip6_ll))   /* root may have deleted it */
            nl_addr6(o, &d->ip6_ll, 64, SCOPE_LINK, ifindex);
    }
    netaddr6_t c;
    for (uint32_t i = 0; !o->err && ipv6_conf_get(d, i, &c) == 0; i++)
        nl_addr6_conf(o, &c, ifindex);
}

static void nl_route4(nl_out_t *o, uint16_t flags, nl_route_t m, int ifindex,
                      uint32_t dst, uint32_t gw, uint32_t src, uint32_t metric)
{
    nl_begin(o, RTM_NEWROUTE, flags);
    nl_put(o, &m, sizeof(m));
    nl_attr_u32(o, RTA_TABLE, m.table);
    if (m.dst_len) nl_attr_ip(o, RTA_DST, dst);
    if (metric)    nl_attr_u32(o, RTA_PRIORITY, metric);
    if (gw)        nl_attr_ip(o, RTA_GATEWAY, gw);
    if (src)       nl_attr_ip(o, RTA_PREFSRC, src);
    nl_attr_u32(o, RTA_OIF, (uint32_t)ifindex);
    nl_end(o);
}

/* one IPv6 route, as Linux's rt6_fill_node puts it: every route has a
 * router preference, medium here (`ip -6 route` prints "pref medium") */
static void nl_route6_msg(nl_out_t *o, const route6_t *r, uint16_t type, uint16_t flags)
{
    nl_route_t m = { .family = AF_INET6, .dst_len = r->plen, .table = TABLE_MAIN,
                     .protocol = r->proto, .scope = SCOPE_UNIVERSE, .type = RTN_UNICAST_ };
    uint8_t pref = ICMPV6_ROUTER_PREF_MEDIUM;
    nl_begin(o, type, flags);
    nl_put(o, &m, sizeof(m));
    nl_attr_u32(o, RTA_TABLE, m.table);
    if (r->plen)   nl_attr(o, RTA_DST, &r->dst, 16);
    nl_attr_u32(o, RTA_PRIORITY, r->metric);
    if (r->has_gw) nl_attr(o, RTA_GATEWAY, &r->gw, 16);
    nl_attr_u32(o, RTA_OIF, (uint32_t)net_ifindex(r->dev));
    nl_attr(o, RTA_PREF, &pref, 1);
    nl_end(o);
}

static int nl_route6(const route6_t *r, void *arg)
{
    nl_out_t *o = arg;
    if (r->dev->admin_down) return 0;   /* set down: its routes are gone, as Linux */
    nl_route6_msg(o, r, RTM_NEWROUTE, NLF_MULTI);
    return o->err;
}

static void nl_multicast(net_namespace_t *ns, socket_t *skip, uint32_t portid, int proto,
                         uint32_t group, const void *data, uint32_t n,
                         int32_t pid, uint32_t uid, uint32_t gid);

/* An IPv6 route root added or deleted through o's socket, told to every
 * socket of the namespace that joined RTNLGRP_IPV6_ROUTE, the asking one
 * too, as Linux's inet6_rt_notify: from the kernel (port 0), with the
 * request's port and sequence number in the message. */
static void nl_notify_route6(nl_out_t *o, const route6_t *r, uint16_t type)
{
    nl_out_t n = { .s = o->s, .seq = o->seq };
    nl_route6_msg(&n, r, type, 0);
    if (n.skb && !n.err)
        nl_multicast(o->s->net_ns, NULL, 0, NETLINK_ROUTE, RTNLGRP_IPV6_ROUTE,
                     n.skb->data, n.skb->len, 0, 0, 0);
    if (n.skb) skb_free(n.skb);
}

/* A device's carrier or up/down state changed: RTM_NEWLINK from the kernel
 * to every socket of its namespace that joined RTNLGRP_LINK, as Linux's
 * rtmsg_ifinfo. NetworkManager waits for it: a carrier that came after it
 * started went unseen, it never ran DHCP and Casper stayed off the network. */
#define RTNLGRP_LINK 1
void netlink_link_notify(netdev_t *d)
{
    int idx = net_ifindex(d);
    if (!idx) return;
    nl_out_t n = { 0 };
    nl_link(&n, d, idx, 0);
    if (n.skb && !n.err)
        nl_multicast(d->net_ns, NULL, 0, NETLINK_ROUTE, RTNLGRP_LINK, n.skb->data, n.skb->len, 0, 0, 0);
    if (n.skb) skb_free(n.skb);
}

/* The IPv4 table (route.c), then loopback's local 127/8 route */
static void nl_dump_routes4(nl_out_t *o)
{
    net_namespace_t *ns = o->s->net_ns;
    route4_t r;
    for (int i = 0; route4_get(ns, i, &r) == 0 && !o->err; i++) {
        nl_route_t m = { .family = AF_INET, .dst_len = mask_prefix(r.mask),
                         .table = TABLE_MAIN, .protocol = r.proto,
                         .scope = r.gw ? SCOPE_UNIVERSE : SCOPE_LINK, .type = RTN_UNICAST_ };
        if (r.dev->link_check && !r.dev->link_up) m.flags = RTNH_F_LINKDOWN_;
        nl_route4(o, NLF_MULTI, m, net_ifindex(r.dev), r.dst, r.gw, r.src, r.metric);
    }
    netdev_t *lo = &ns->lo;
    if (!lo->ip) return;   /* no address, no local route, as Linux */
    nl_route_t m = { .family = AF_INET, .dst_len = mask_prefix(lo->mask), .table = TABLE_LOCAL,
                     .protocol = PROTO_KERNEL, .scope = SCOPE_HOST, .type = RTN_LOCAL_ };
    nl_route4(o, NLF_MULTI, m, net_ifindex(lo), lo->ip & lo->mask, 0, lo->ip, 0);
}

static void nl_dump_routes6(nl_out_t *o)
{
    route6_walk(o->s->net_ns, nl_route6, o);
}

/* attribute `want` inside the attribute run p[0..len), or NULL */
static const void *nl_find(const uint8_t *p, size_t len, uint16_t want, uint16_t *out_len)
{
    while (len >= sizeof(nl_attr_t)) {
        nl_attr_t a;
        memcpy(&a, p, sizeof(a));
        if (a.len < sizeof(a) || a.len > len) return NULL;
        if (a.type == want) { *out_len = (uint16_t)(a.len - sizeof(a)); return p + sizeof(a); }
        uint32_t adv = (a.len + 3u) & ~3u;
        if (adv >= len) return NULL;
        p += adv; len -= adv;
    }
    return NULL;
}

/* RTM_GETLINK for one device: by ifi_index, else by IFLA_IFNAME */
static int nl_get_link(nl_out_t *o, const uint8_t *body, size_t blen)
{
    net_namespace_t *ns = o->s->net_ns;
    nl_link_t req;
    if (blen < sizeof(req)) return -EINVAL;
    memcpy(&req, body, sizeof(req));

    uint16_t nlen = 0;
    const char *name = nl_find(body + sizeof(req), blen - sizeof(req), IFLA_IFNAME, &nlen);
    netdev_t *d;
    for (int i = 0; (d = net_dev_in(ns, i)); i++) {
        if (req.index ? req.index == net_ifindex(d)
                      : (name && nlen && strlen(d->name) + 1 == nlen &&
                         memcmp(d->name, name, nlen) == 0)) {
            nl_link(o, d, net_ifindex(d), 0);
            return 0;
        }
    }
    return -ENODEV;
}

/* RTM_GETROUTE for one destination (`ip route get`): IPv4, the same choice
 * net_route_dev makes (route4_lookup), against the socket's namespace;
 * RTA_OIF in the request restricts it to that device, as SO_BINDTODEVICE does. */
static int nl_get_route(nl_out_t *o, const uint8_t *body, size_t blen)
{
    net_namespace_t *ns = o->s->net_ns;
    nl_route_t req;
    if (blen < sizeof(req)) return -EINVAL;
    memcpy(&req, body, sizeof(req));
    if (req.family != AF_INET) return -EOPNOTSUPP;

    uint32_t dst = 0, oifx = 0;
    uint16_t alen = 0;
    const uint8_t *attrs = body + sizeof(req);
    size_t attrs_len = blen - sizeof(req);
    const void *a = nl_find(attrs, attrs_len, RTA_DST, &alen);
    if (a && alen == 4) { memcpy(&dst, a, 4); dst = ntohl(dst); }
    a = nl_find(attrs, attrs_len, RTA_OIF, &alen);
    if (a && alen == 4) memcpy(&oifx, a, 4);
    netdev_t *oif = NULL;
    if (oifx && !(oif = net_dev_in(ns, (int)oifx - 1))) return -ENODEV;

    nl_route_t m = { .family = AF_INET, .dst_len = 32, .table = TABLE_MAIN,
                     .protocol = PROTO_BOOT, .scope = SCOPE_UNIVERSE,
                     .type = RTN_UNICAST_, .flags = RTM_F_CLONED_ };
    uint32_t nh;
    netdev_t *d = route4_lookup(ns, dst, oif, &nh);
    if (!d) return -ENETUNREACH;
    if (d == &ns->lo || d->ip == dst) {         /* one of ours: looped back */
        m.table = TABLE_LOCAL; m.scope = SCOPE_HOST; m.type = RTN_LOCAL_;
        nl_route4(o, 0, m, net_ifindex(&ns->lo), dst, 0, d == &ns->lo ? ns->lo.ip : dst, 0);
        return 0;
    }
    nl_route4(o, 0, m, net_ifindex(d), dst, nh != dst ? nh : 0, d->ip, 0);
    return 0;
}

/* ── changes (root only) ─────────────────────────────────────────────────── */

/* The route an RTM_NEWROUTE/RTM_DELROUTE names, in route4_t terms */
static int nl_parse_route(nl_out_t *o, const uint8_t *body, size_t blen, route4_t *r)
{
    net_namespace_t *ns = o->s->net_ns;
    nl_route_t req;
    if (blen < sizeof(req)) return -EINVAL;
    memcpy(&req, body, sizeof(req));
    if (req.family != AF_INET) return req.family == AF_INET6 ? -EOPNOTSUPP : -EAFNOSUPPORT;
    if (req.dst_len > 32) return -EINVAL;

    const uint8_t *at = body + sizeof(req);
    size_t alen = blen - sizeof(req);
    uint16_t n = 0;
    uint32_t v, table = req.table;
    const void *a;
    if ((a = nl_find(at, alen, RTA_TABLE, &n)) && n == 4) memcpy(&table, a, 4);
    if (table != TABLE_UNSPEC && table != TABLE_MAIN) return -EOPNOTSUPP;   /* one table */

    memset(r, 0, sizeof(*r));
    r->mask  = req.dst_len ? ~0u << (32 - req.dst_len) : 0;
    r->proto = req.protocol;
    if ((a = nl_find(at, alen, RTA_DST, &n)) && n == 4)      { memcpy(&v, a, 4); r->dst = ntohl(v) & r->mask; }
    if ((a = nl_find(at, alen, RTA_GATEWAY, &n)) && n == 4)  { memcpy(&v, a, 4); r->gw = ntohl(v); }
    if ((a = nl_find(at, alen, RTA_PRIORITY, &n)) && n == 4) memcpy(&r->metric, a, 4);
    if ((a = nl_find(at, alen, RTA_PREFSRC, &n)) && n == 4)  { memcpy(&v, a, 4); r->src = ntohl(v); }
    if ((a = nl_find(at, alen, RTA_OIF, &n)) && n == 4) {
        memcpy(&v, a, 4);
        if (v == 0 || !(r->dev = net_dev_in(ns, (int)v - 1))) return -ENODEV;
    }
    return req.flags & RTNH_F_ONLINK_ ? 1 : 0;
}

/* The IPv6 route an RTM_NEWROUTE/RTM_DELROUTE names. As Linux's
 * rtm_to_fib6_config: the prefix in RTA_DST (masked to its length), the
 * device in RTA_OIF, the gateway in RTA_GATEWAY, the metric in RTA_PRIORITY;
 * the main table only. 1 when the request says onlink, else 0, or -errno. */
static int nl_parse_route6(nl_out_t *o, const uint8_t *body, size_t blen, route6_t *r)
{
    nl_route_t req;
    memcpy(&req, body, sizeof(req));
    if (req.dst_len > 128) return -EINVAL;
    const uint8_t *at = body + sizeof(req);
    size_t alen = blen - sizeof(req);
    uint16_t n = 0;
    uint32_t v, table = req.table;
    const void *a;
    if ((a = nl_find(at, alen, RTA_TABLE, &n)) && n == 4) memcpy(&table, a, 4);
    if (table != TABLE_UNSPEC && table != TABLE_MAIN) return -EOPNOTSUPP;   /* one table */
    memset(r, 0, sizeof(*r));
    r->plen  = req.dst_len;
    r->proto = req.protocol;
    if ((a = nl_find(at, alen, RTA_DST, &n)) && n == 16)      memcpy(&r->dst, a, 16);
    if ((a = nl_find(at, alen, RTA_GATEWAY, &n)) && n == 16)  { memcpy(&r->gw, a, 16); r->has_gw = 1; }
    if ((a = nl_find(at, alen, RTA_PRIORITY, &n)) && n == 4)  memcpy(&r->metric, a, 4);
    if ((a = nl_find(at, alen, RTA_OIF, &n)) && n == 4) {
        memcpy(&v, a, 4);
        if (v == 0 || !(r->dev = net_dev_in(o->s->net_ns, (int)v - 1))) return -ENODEV;
    }
    if (r->has_gw && in6_is_unspec(&r->gw)) r->has_gw = 0;   /* :: is no gateway */
    return req.flags & RTNH_F_ONLINK_ ? 1 : 0;
}

/* RTM_NEWROUTE for IPv6: NetworkManager's routes when it runs IPv6 itself
 * (fe80::/64 and the advertised prefixes on the device, the default via the
 * router). As Linux: plain unicast in the main table; without a metric 1024;
 * a gateway must be reachable on a link (a link-local one on the device
 * given), unless onlink; a device with IPv6 off is EACCES. A preferred source
 * is not offered: source selection here does not read it. */
static int nl_new_route6(nl_out_t *o, const nl_hdr_t *h, const uint8_t *body, size_t blen)
{
    net_namespace_t *ns = o->s->net_ns;
    route6_t r;
    int onlink = nl_parse_route6(o, body, blen, &r);
    if (onlink < 0) return onlink;
    if (((const nl_route_t *)body)->type != RTN_UNICAST_) return -EOPNOTSUPP;
    uint16_t n = 0;
    if (nl_find(body + sizeof(nl_route_t), blen - sizeof(nl_route_t), RTA_PREFSRC, &n)) return -EOPNOTSUPP;
    if (!r.metric) r.metric = RT6_METRIC_USER;
    if (r.has_gw && !onlink) {
        if (in6_is_ll(&r.gw)) {
            if (!r.dev) return -EINVAL;   /* a link-local gateway needs its link */
        } else {
            in6_addr_t nh;
            netdev_t *gd = route6_lookup(ns, &r.gw, r.dev, &nh);
            if (!gd || !in6_eq(&nh, &r.gw)) return -EHOSTUNREACH;   /* not on a link */
            r.dev = gd;
        }
    }
    if (!r.dev) return -ENODEV;
    if (r.dev->ip6_cnf.disable_ipv6) return -EACCES;
    if (r.dev->admin_down) return -ENETDOWN;

    int mode = RT_ADD;
    if (h->flags & NLF_REPLACE) mode = (h->flags & NLF_CREATE) ? RT_REPLACE : RT_CHANGE;
    else if (!(h->flags & NLF_CREATE)) mode = RT_CHANGE;
    int rc = route6_add(ns, &r, mode);
    if (rc == 0) {   /* told as stored: the prefix masked to its length */
        for (unsigned b = 0; b < 16; b++) {
            unsigned keep = r.plen > b * 8 ? r.plen - b * 8 : 0;
            if (keep < 8) r.dst.s6[b] &= (uint8_t)(0xff00 >> keep);
        }
        nl_notify_route6(o, &r, RTM_NEWROUTE);
    }
    return rc;
}

/* RTM_NEWROUTE: `ip route add|replace|change|append`. Only plain unicast
 * routes in the main table; the gateway must be on a link we have a route on
 * (or the request says "onlink"); a preferred source must be the device's own
 * address, since a Ranix device has one IPv4 address. */
static int nl_new_route(nl_out_t *o, const nl_hdr_t *h, const uint8_t *body, size_t blen)
{
    net_namespace_t *ns = o->s->net_ns;
    if (blen >= sizeof(nl_route_t) && ((const nl_route_t *)body)->family == AF_INET6)
        return nl_new_route6(o, h, body, blen);
    route4_t r;
    int onlink = nl_parse_route(o, body, blen, &r);
    if (onlink < 0) return onlink;
    if (((const nl_route_t *)body)->type != RTN_UNICAST_) return -EOPNOTSUPP;

    int mode = RT_ADD;
    if (h->flags & NLF_REPLACE) mode = (h->flags & NLF_CREATE) ? RT_REPLACE : RT_CHANGE;
    else if (!(h->flags & NLF_CREATE)) mode = RT_CHANGE;
    return route4_add_user(ns, &r, onlink, mode);
}

/* AF_INET6 RTM_NEWADDR / RTM_DELADDR: `ip -6 addr add|replace|del`, and
 * systemd giving a new namespace's lo its ::1. As Linux's inet6_rtm_newaddr:
 * the address is IFA_LOCAL, else IFA_ADDRESS; the flags are the header's
 * byte unless IFA_FLAGS gives all 32 bits; IFA_CACHEINFO carries the
 * preferred and valid lifetimes (forever without it). ipv6.c keeps them. */
static int nl_change_addr6(nl_out_t *o, const nl_hdr_t *h, const nl_addr_t *req,
                           const uint8_t *at, size_t alen)
{
    if (req->prefixlen > 128) return -EINVAL;
    netdev_t *d = req->index ? net_dev_in(o->s->net_ns, (int)req->index - 1) : NULL;
    if (!d) return -ENODEV;
    uint16_t n = 0;
    const void *a = nl_find(at, alen, IFA_LOCAL, &n);
    if (!a || n != 16) a = nl_find(at, alen, IFA_ADDRESS, &n);
    if (!a || n != 16) return -EINVAL;
    in6_addr_t addr;
    memcpy(&addr, a, 16);
    if (h->type == RTM_DELADDR) return ipv6_addr_del(d, &addr, req->prefixlen);

    uint32_t flags = req->flags, pref = 0xFFFFFFFFu, valid = 0xFFFFFFFFu;
    const void *f = nl_find(at, alen, IFA_FLAGS, &n);
    if (f && n == 4) memcpy(&flags, f, 4);
    const void *ci = nl_find(at, alen, IFA_CACHEINFO, &n);
    if (ci && n >= 8) {
        memcpy(&pref, ci, 4);
        memcpy(&valid, (const uint8_t *)ci + 4, 4);
    }
    int replace = (h->flags & NLF_REPLACE) && !(h->flags & NLF_EXCL);
    return ipv6_addr_add(d, &addr, req->prefixlen, flags, valid, pref, replace);
}

/* RTM_NEWADDR / RTM_DELADDR: `ip addr add|replace|del`. A Ranix device has one
 * IPv4 address: adding a second is refused (EOPNOTSUPP) rather than taken in
 * place of the first, unless the request says replace. IPv6 goes to
 * nl_change_addr6. */
static int nl_change_addr(nl_out_t *o, const nl_hdr_t *h, const uint8_t *body, size_t blen)
{
    nl_addr_t req;
    if (blen < sizeof(req)) return -EINVAL;
    memcpy(&req, body, sizeof(req));
    if (req.family == AF_INET6)
        return nl_change_addr6(o, h, &req, body + sizeof(req), blen - sizeof(req));
    if (req.family != AF_INET) return -EOPNOTSUPP;   /* Linux: no handler for the family */
    if (req.prefixlen > 32) return -EINVAL;
    netdev_t *d = req.index ? net_dev_in(o->s->net_ns, (int)req.index - 1) : NULL;
    if (!d) return -ENODEV;
    const uint8_t *at = body + sizeof(req);
    size_t alen = blen - sizeof(req);
    uint16_t n = 0;
    uint32_t v = 0, ip = 0;
    const void *a = nl_find(at, alen, IFA_LOCAL, &n);
    if (!a || n != 4) a = nl_find(at, alen, IFA_ADDRESS, &n);
    if (a && n == 4) { memcpy(&v, a, 4); ip = ntohl(v); }
    uint32_t mask = req.prefixlen ? ~0u << (32 - req.prefixlen) : 0;

    if (h->type == RTM_DELADDR) {
        if (!d->ip || (ip && ip != d->ip) || (req.prefixlen && mask != d->mask)) return -EADDRNOTAVAIL;
        net_addr4_set(d, 0, 0);
        d->static_ip = 1;   /* root took it away: no DHCP takes it back (ifconfig 0.0.0.0 would) */
        return 0;
    }
    if (!ip) return -EINVAL;
    if (d->ip == ip && d->mask == mask) return (h->flags & NLF_EXCL) ? -EEXIST : 0;
    if (d->ip && !(h->flags & NLF_REPLACE)) return -EOPNOTSUPP;   /* one address per device */
    net_addr4_set(d, ip, mask);
    return 0;
}

/* RTM_DELROUTE: `ip route del`; fields left out match anything */
static int nl_del_route(nl_out_t *o, const uint8_t *body, size_t blen)
{
    if (blen >= sizeof(nl_route_t) && ((const nl_route_t *)body)->family == AF_INET6) {
        route6_t r6, gone;
        int rc = nl_parse_route6(o, body, blen, &r6);
        if (rc >= 0) rc = route6_del(o->s->net_ns, &r6, &gone);
        if (rc == 0) nl_notify_route6(o, &gone, RTM_DELROUTE);
        return rc;
    }
    route4_t r;
    int rc = nl_parse_route(o, body, blen, &r);
    if (rc < 0) return rc;
    return route4_del(o->s->net_ns, &r);
}

#define IFLA_TXQLEN    13
#define IFLA_AF_SPEC   26
#define IFLA_GROUP     27
#define IFLA_INET_CONF          1
#define IFLA_INET6_TOKEN        7
#define IFLA_INET6_ADDR_GEN_MODE 8

/* IFLA_AF_SPEC of a link change: per family, the settings we keep. IPv6's
 * address generation mode (eui64, none, stable-privacy, random: 0-3) is kept
 * on the device; IPv4's conf values are taken as they are, none of them
 * changes how this stack behaves yet. */
static int nl_link_af_spec(netdev_t *d, const uint8_t *p, size_t n)
{
    while (n >= sizeof(nl_attr_t)) {
        nl_attr_t f;
        memcpy(&f, p, sizeof(f));
        if (f.len < sizeof(f) || f.len > n) return -EINVAL;
        const uint8_t *q = p + sizeof(f);
        size_t ql = f.len - sizeof(f);
        int fam = f.type & 0x3fff;
        if (fam != AF_INET && fam != AF_INET6) return -EAFNOSUPPORT;
        while (ql >= sizeof(nl_attr_t)) {
            nl_attr_t g;
            memcpy(&g, q, sizeof(g));
            if (g.len < sizeof(g) || g.len > ql) return -EINVAL;
            int t = g.type & 0x3fff;
            if (fam == AF_INET6 && t == IFLA_INET6_ADDR_GEN_MODE) {
                if (g.len < sizeof(g) + 1 || q[sizeof(g)] > 3) return -EINVAL;
                d->addr_gen_mode = q[sizeof(g)];
            } else if (!(fam == AF_INET && t == IFLA_INET_CONF) && !(fam == AF_INET6 && t == IFLA_INET6_TOKEN)) {
                return -EOPNOTSUPP;
            }
            uint32_t adv = (g.len + 3u) & ~3u;
            if (adv >= ql) break;
            q += adv; ql -= adv;
        }
        uint32_t adv = (f.len + 3u) & ~3u;
        if (adv >= n) break;
        p += adv; n -= adv;
    }
    return 0;
}

/* RTM_NEWLINK/RTM_SETLINK on an existing device: IFF_UP, the MTU, IFLA_AF_SPEC. A new
 * device (NEWLINK + CREATE for a name we lack) cannot be made here. */
static int nl_set_link(nl_out_t *o, const nl_hdr_t *h, const uint8_t *body, size_t blen)
{
    net_namespace_t *ns = o->s->net_ns;
    nl_link_t req;
    if (blen < sizeof(req)) return -EINVAL;
    memcpy(&req, body, sizeof(req));

    const uint8_t *at = body + sizeof(req);
    size_t alen = blen - sizeof(req);
    uint16_t nlen = 0;
    const char *name = nl_find(at, alen, IFLA_IFNAME, &nlen);
    netdev_t *d = NULL;
    if (req.index > 0) {
        d = net_dev_by_index(ns, req.index);
    } else if (name && nlen) {
        netdev_t *e;
        for (int i = 0; (e = net_dev_in(ns, i)); i++)
            if (strlen(e->name) + 1 == nlen && memcmp(e->name, name, nlen) == 0) d = e;
    } else if (h->type == RTM_SETLINK) {
        return -EINVAL;
    }
    if (!d) return (h->type == RTM_NEWLINK && (h->flags & NLF_CREATE)) ? -EOPNOTSUPP : -ENODEV;

    /* The attributes NetworkManager and systemd-networkd send with every link
     * they take over: the MTU, the queue length and group, and in IFLA_AF_SPEC
     * IPv6's address generation mode (NM sets "none" and makes its own) and
     * IPv4's conf. Each was EOPNOTSUPP, and NM warned "do-change-link failure
     * 95" for every device at every start (Casper, 12-15). Checked first, so a
     * request is applied whole or not at all; anything else stays EOPNOTSUPP. */
    uint32_t mtu = 0;
    char want[IFNAMSIZ] = { 0 };
    int rename = 0;
    while (alen >= sizeof(nl_attr_t)) {
        nl_attr_t a;
        memcpy(&a, at, sizeof(a));
        if (a.len < sizeof(a) || a.len > alen) return -EINVAL;
        const uint8_t *v = at + sizeof(a);
        size_t vl = a.len - sizeof(a);
        switch (a.type & 0x3fff) {   /* NLA_F_NESTED, NLA_F_NET_BYTEORDER */
        case IFLA_IFNAME: {   /* the name to find it by, or beside an index its new one */
            if (req.index <= 0) break;
            size_t w = 0;
            while (w < vl && v[w]) w++;
            if (w >= sizeof(want)) return -ERANGE;
            memcpy(want, v, w);
            rename = w != 0;
            break;
        }
        case IFLA_MTU:
            if (vl < 4) return -EINVAL;
            memcpy(&mtu, v, 4);
            if (mtu < 1280 || mtu > 1500) return -EINVAL;   /* as SIOCSIFMTU here */
            break;
        case IFLA_TXQLEN: case IFLA_GROUP: break;          /* no queue, no groups to keep */
        case IFLA_AF_SPEC: {
            int r = nl_link_af_spec(d, v, vl);
            if (r) return r;
            break;
        }
        default: return -EOPNOTSUPP;
        }
        uint32_t adv = (a.len + 3u) & ~3u;
        if (adv >= alen) break;
        at += adv; alen -= adv;
    }
    if (rename) {
        int r = net_rename(d, want);
        if (r) return r;
    }
    if (mtu) d->mtu = (uint16_t)mtu;
    if (!req.flags && !req.change) return 0;
    /* change == 0 means "all of flags", as on Linux */
    if (req.change && !(req.change & IF_UP)) return 0;
    return net_set_admin_up(d, (req.flags & IF_UP) != 0);
}

static void nl_dump(nl_out_t *o, uint16_t type, int family)
{
    netdev_t *d;
    if (type == RTM_GETROUTE && family != AF_INET6) nl_dump_routes4(o);
    if (type == RTM_GETROUTE && family == AF_INET) { nl_done(o); return; }
    for (int i = 0; (d = net_dev_in(o->s->net_ns, i)) && !o->err; i++) {
        if (type == RTM_GETLINK) {
            nl_link(o, d, net_ifindex(d), NLF_MULTI);
        } else if (type == RTM_GETADDR) {
            nl_dump_addrs(o, d, net_ifindex(d), family);
        }
    }
    if (type == RTM_GETROUTE && family != AF_INET && !o->err) nl_dump_routes6(o);
    nl_done(o);
}

/* NETLINK_GENERIC: kernel/net/genetlink.c (the controller and the families) */

/* rtnetlink tables Linux always registers that Ranix does not fill yet:
 * neighbours (30), rules (34), qdiscs (38), classes (42), filters (46),
 * netconf (82), nexthops (106). systemd-networkd dumps them all at start and
 * gives up on EOPNOTSUPP; Linux answers an empty table with NLMSG_DONE. */
static int nl_kind_known(uint16_t type)
{
    static const uint16_t gets[] = { 30, 34, 38, 42, 46, 82, 106 };
    for (unsigned i = 0; i < sizeof gets / sizeof gets[0]; i++)
        if (type == gets[i]) return 1;
    return 0;
}

static void nl_handle(nl_out_t *o, const nl_hdr_t *h, const uint8_t *body, size_t blen)
{
    int err = 0;

    if (o->s->proto == NETLINK_GENERIC_) {
        nl_flush(o);   /* genetlink queues its own datagrams, after anything before */
        genl_request(o->s, (const genl_nlhdr_t *)h, body, (uint32_t)blen);
        return;
    }

    if ((h->flags & NLF_REQUEST) && h->type >= NLT_RT_FIRST) {
        if (((h->type - NLT_RT_FIRST) & 3) != RTM_KIND_GET) {
            if (!net_capable(o->s->net_ns, CAP_NET_ADMIN)) err = -EPERM;   /* a rootless container's own too */
            else if (h->type == RTM_NEWROUTE) err = nl_new_route(o, h, body, blen);
            else if (h->type == RTM_DELROUTE) err = nl_del_route(o, body, blen);
            else if (h->type == RTM_NEWADDR || h->type == RTM_DELADDR)
                err = nl_change_addr(o, h, body, blen);
            else if (h->type == RTM_NEWLINK || h->type == RTM_SETLINK)
                err = nl_set_link(o, h, body, blen);
            else err = -EOPNOTSUPP;   /* deleting links: not here */
        } else if (h->type != RTM_GETLINK && h->type != RTM_GETADDR && h->type != RTM_GETROUTE) {
            if ((h->flags & NLF_DUMP) == NLF_DUMP && nl_kind_known(h->type)) {
                nl_done(o);   /* a table Linux has and we keep empty: an empty dump */
                return;
            }
            err = -95; /* EOPNOTSUPP */
        } else if ((h->flags & NLF_DUMP) == NLF_DUMP) {
            /* the first byte of every request body is the address family */
            nl_dump(o, h->type, blen ? body[0] : AF_UNSPEC_);
            return;
        } else if (h->type == RTM_GETLINK) {
            err = nl_get_link(o, body, blen);
        } else if (h->type == RTM_GETROUTE) {
            err = nl_get_route(o, body, blen);
        } else {
            err = -95; /* a single-address get has no rtnetlink meaning */
        }
    }
    if (err || (h->flags & NLF_ACK)) {
        nl_flush(o);    /* the ack is its own datagram, after any reply */
        nl_ack(o, h, err);
    }
}

/* One datagram from userspace: any number of messages, each answered in order.
 * A message whose length does not fit ends the batch silently, as on Linux. */
int netlink_request(socket_t *s, const void *buf, size_t len)
{
    int r = netlink_bind(s, 0, s->nl_groups);
    if (r) return r;

    nl_out_t o = { .s = s };
    const uint8_t *p = buf;
    while (len >= sizeof(nl_hdr_t)) {
        nl_hdr_t h;
        memcpy(&h, p, sizeof(h));
        if (h.len < sizeof(h) || h.len > len) break;
        if (s->rcv_buffered > NL_RCV_MAX) { o.err = -105; break; } /* ENOBUFS */
        o.seq = h.seq;
        nl_handle(&o, &h, p + sizeof(h), h.len - sizeof(h));
        nl_flush(&o);
        if (o.err) break;
        uint32_t adv = (h.len + 3u) & ~3u;
        if (adv >= len) break;
        p += adv; len -= adv;
    }
    return o.err;
}

/* ── receive ─────────────────────────────────────────────────────────────── */

#define MSG_PEEK_  0x02
#define MSG_TRUNC_ 0x20

/* one datagram of raw bytes onto a netlink socket, from the kernel (mq_notify's
 * SIGEV_THREAD cookie). 0, or -ENOMEM / -ENOBUFS. */
int netlink_post(socket_t *s, const void *data, uint32_t n)
{
    if (n > SKB_DATA_MAX) return -EINVAL;
    nl_out_t o = { .s = s };
    o.skb = skb_alloc();
    if (!o.skb) return -ENOMEM;
    memcpy(o.skb->data, data, n);
    o.skb->len = (uint16_t)n;
    nl_flush(&o);
    return o.err;
}

long netlink_recv(socket_t *s, const k_iovec *iov, uint64_t niov, int flags,
                  int nonblock, int *out_flags, nl_from_t *from, int kind)
{
    uint64_t deadline = s->rcv_timeo ? kernel_ticks + s->rcv_timeo : 0;
    int peek = flags & MSG_PEEK_;
    /* a peeked skb stays queued for a sibling thread to free: copy it under the
     * lock, into room bytes, which the loop makes as many as the datagram has */
    uint8_t *peeked = NULL;
    uint32_t room = 0;

    skb_t *skb = NULL;
    const uint8_t *src;
    uint32_t total;
    long ret;
    for (;;) {
        uint64_t f = spin_lock_irq(&s->recv_lock);
        if (s->so_error) {   /* datagrams were dropped: said once, as Linux */
            ret = -s->so_error;
            s->so_error = 0;
            spin_unlock_irq(&s->recv_lock, f);
            goto out;
        }
        skb = s->recv_head;
        if (skb && peek && skb->len > room) {
            room = skb->len;
            spin_unlock_irq(&s->recv_lock, f);
            if (peeked) kfree(peeked);
            peeked = kmalloc(room);
            skb = NULL;
            if (!peeked) return -ENOMEM;
            continue;   /* another may be first by now: measured again */
        }
        if (skb) {
            total = skb->len;
            if (from) {
                from->portid = skb->nl_portid;
                from->group  = skb->nl_group;
                from->pid    = skb->cred_pid;
                from->uid    = skb->cred_uid;
                from->gid    = skb->cred_gid;
            }
            if (peek) {
                memcpy(peeked, skb->data, total);
                skb = NULL;
            } else {
                s->recv_head = skb->next;
                if (!s->recv_head) s->recv_tail = NULL;
                s->rcv_buffered -= total;
            }
            spin_unlock_irq(&s->recv_lock, f);
            src = peek ? peeked : skb->data;
            break;
        }
        if (nonblock) { spin_unlock_irq(&s->recv_lock, f); ret = -11; goto out; }
        if (deadline && kernel_ticks >= deadline) {
            spin_unlock_irq(&s->recv_lock, f); ret = -11; goto out;   /* SO_RCVTIMEO */
        }
        s->recv_waiter = task_current();
        if (deadline) { task_current()->wake_deadline = deadline; sched_note_wake_deadline(deadline); }
        task_sleep_unlock(&s->recv_lock, f);
        task_current()->wake_deadline = 0;
        if (task_has_actionable_signal()) { s->recv_waiter = NULL; ret = -4; goto out; }
    }

    uint32_t done = 0;
    for (uint64_t i = 0; i < niov && done < total; i++) {
        uint32_t c = total - done;
        if (iov[i].len < c) c = (uint32_t)iov[i].len;
        if (c && copy_to_buf(iov[i].base, src + done, c, kind) != 0) { ret = -14; goto out; }
        done += c;
    }
    *out_flags = (done < total) ? MSG_TRUNC_ : 0;
    ret = (flags & MSG_TRUNC_) ? (long)total : (long)done;
out:
    if (peek) kfree(peeked);
    else      skb_free(skb);
    return ret;
}

/* ── NETLINK_KOBJECT_UEVENT ──────────────────────────────────────────────── */

#define NL_GROUPS 32   /* groups a socket can join: Linux's minimum per protocol */

/* one copy of data onto s, marked with its sender for recvmsg */
static int nl_deliver(socket_t *s, const void *data, uint32_t n, uint32_t portid,
                      uint32_t group, int32_t pid, uint32_t uid, uint32_t gid)
{
    skb_t *skb = skb_alloc_big(n);
    if (!skb) return -ENOMEM;
    memcpy(skb->data, data, n);
    skb->len       = (uint16_t)n;
    skb->nl_portid = portid;
    skb->nl_group  = group;
    skb->cred_pid  = pid;
    skb->cred_uid  = uid;
    skb->cred_gid  = gid;
    return nl_queue(s, skb, 1);
}

#define NL_BATCH 16

/* To every socket of proto that joined group, but skip: ns the namespace of
 * the listeners (NULL: every one, as for the kernel's untagged uevents), portid
 * the sender's port (0: the kernel). A full receiver loses the datagram; the
 * others still get it. */
static void nl_multicast(net_namespace_t *ns, socket_t *skip, uint32_t portid, int proto,
                         uint32_t group, const void *data, uint32_t n,
                         int32_t pid, uint32_t uid, uint32_t gid)
{
    uint32_t mask = 1u << (group - 1);
    int next = 0;
    for (;;) {
        socket_t *m[NL_BATCH];
        int k = 0, i;
        uint64_t f = spin_lock_irq(&gsock_lock);
        for (i = next; i < gsock_cap && k < NL_BATCH; i++) {
            socket_t *o = gsock[i];
            if (!o || o == skip || o->domain != AF_NETLINK || o->proto != proto) continue;
            if (!(o->nl_groups & mask)) continue;
            if (ns && o->net_ns != ns) continue;
            sock_hold(o);
            m[k++] = o;
        }
        int end = i >= gsock_cap;
        spin_unlock_irq(&gsock_lock, f);
        next = i;
        for (int j = 0; j < k; j++) {
            nl_deliver(m[j], data, n, portid, group, pid, uid, gid);
            sock_put(m[j]);
        }
        if (end) return;
    }
}

void netlink_kernel_multicast(int proto, uint32_t group, const void *data, uint32_t len)
{
    if (group == 0 || group > NL_GROUPS || len > NETLINK_SEND_MAX) return;
    nl_multicast(NULL, NULL, 0, proto, group, data, len, 0, 0, 0);
}

/* the same to the listeners of one namespace (a wiphy's events) */
void netlink_ns_multicast(int proto, net_namespace_t *ns, uint32_t group, const void *data, uint32_t n)
{
    if (group == 0 || group > NL_GROUPS || n > NETLINK_SEND_MAX) return;
    nl_multicast(ns, NULL, 0, proto, group, data, n, 0, 0, 0);
}

/* An answer to s from the kernel: queued past the socket's receive buffer
 * bound, as the replies built above are (the asker reads them next). */
int netlink_reply(socket_t *s, const void *data, uint32_t n)
{
    if (n > 0xffffu) return -EMSGSIZE;
    skb_t *skb = skb_alloc_big(n);
    if (!skb) return -ENOMEM;
    memcpy(skb->data, data, n);
    skb->len = (uint16_t)n;
    return nl_queue(s, skb, 0);
}

/* From the kernel to the socket bound to portid in ns: ECONNREFUSED if none */
int netlink_unicast_port(int proto, net_namespace_t *ns, uint32_t portid, const void *data, uint32_t n)
{
    socket_t *to = NULL;
    uint64_t f = spin_lock_irq(&gsock_lock);
    for (int i = 0; i < gsock_cap; i++) {
        socket_t *o = gsock[i];
        if (o && o->domain == AF_NETLINK && o->proto == proto && o->net_ns == ns && o->nl_pid == portid) {
            to = o;
            sock_hold(o);
            break;
        }
    }
    spin_unlock_irq(&gsock_lock, f);
    if (!to) return -ECONNREFUSED;
    int r = nl_deliver(to, data, n, 0, 0, 0, 0, 0);
    sock_put(to);
    return r;
}

/* A send on a uevent socket. To a group or a port: CAP_NET_ADMIN only, as on
 * Linux (measured: EPERM for others, also to their own port), and only the
 * lowest group named. To a port: that socket, ECONNREFUSED if no socket of
 * this protocol has it. To the kernel (port 0): taken and dropped. */
long netlink_uevent_send(socket_t *s, const void *buf, uint32_t len,
                         uint32_t dst_pid, uint32_t dst_groups)
{
    int r = netlink_bind(s, 0, s->nl_groups);
    if (r) return r;
    if ((dst_groups || dst_pid) && !net_capable(s->net_ns, CAP_NET_ADMIN)) return -EPERM;
    process_t *p = task_current();
    int32_t pid = p ? (int32_t)p->tgid : 0;
    uint32_t uid = p ? p->uid : 0, gid = p ? p->gid : 0;

    if (dst_groups) {
        uint32_t g = 1;
        while (!(dst_groups & 1)) { dst_groups >>= 1; g++; }
        nl_multicast(s->net_ns, s, s->nl_pid, s->proto, g, buf, len, pid, uid, gid);
    }
    if (!dst_pid) return (long)len;

    socket_t *to = NULL;
    uint64_t f = spin_lock_irq(&gsock_lock);
    for (int i = 0; i < gsock_cap; i++) {
        socket_t *o = gsock[i];
        if (o && o->domain == AF_NETLINK && o->proto == s->proto &&
            o->net_ns == s->net_ns && o->nl_pid == dst_pid) {
            to = o;
            sock_hold(o);
            break;
        }
    }
    spin_unlock_irq(&gsock_lock, f);
    if (!to) return -ECONNREFUSED;
    r = nl_deliver(to, buf, len, s->nl_pid, 0, pid, uid, gid);
    sock_put(to);
    if (r == -ENOBUFS) return -EAGAIN;   /* the receiver is full */
    return r < 0 ? r : (long)len;
}

/* SOL_NETLINK: NETLINK_ADD_MEMBERSHIP (1) and NETLINK_DROP_MEMBERSHIP (2) of
 * groups 1..32, and NETLINK_PKTINFO (3); the other options are accepted with
 * no effect (1). */
long netlink_setsockopt(socket_t *s, int opt, int val)
{
    if (opt == NETLINK_PKTINFO) { s->nl_pktinfo = val != 0; return 0; }
    if (opt != 1 && opt != 2) return 1;
    if (val <= 0 || val > NL_GROUPS) return -EINVAL;
    int r = netlink_bind(s, 0, s->nl_groups);   /* joining binds, as Linux */
    if (r) return r;
    uint64_t f = spin_lock_irq(&gsock_lock);
    if (opt == 1) s->nl_groups |= 1u << (val - 1);
    else          s->nl_groups &= ~(1u << (val - 1));
    spin_unlock_irq(&gsock_lock, f);
    return 0;
}
