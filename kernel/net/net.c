/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/board.h>
#include <kernel/net/net.h>
#include <kernel/net/netconsole.h>
#include <kernel/net/arp.h>
#include <kernel/net/neighq.h>
#include <kernel/net/socket.h>
#include <kernel/net/eth.h>
#include <kernel/net/ipv6.h>
#include <kernel/net/ndp.h>
#include <kernel/net/route.h>
#include <kernel/hal.h>
#include <kernel/errno.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/kprintf.h>
#include <kernel/proc.h>
#include <kernel/domain.h>
#include <kernel/sync.h>
#include <kernel/capabilities.h>
#include <kernel/user_namespace.h>
#include <kernel/nsproxy.h>
#include <kernel/cgroup.h>
#include <kernel/time.h>
#include <kernel/sleep.h>
#include <kernel/rootfs.h>
#include <kernel/cmdline.h>
#include <kernel/vfs.h>

/* ── SKB allocator (heap-based, no fixed pool) ───────────── */

skb_t *skb_alloc(void)
{
    skb_t *s = kmalloc(sizeof(*s));
    if (!s) return NULL;
    int64_t ns;
    s->data = s->buf + SKB_HEADROOM;
    s->len  = 0;
    s->looped = 0;
    s->ip6_info = 0;
    clock_real_now(&s->tstamp_sec, &ns);
    s->tstamp_nsec = (int32_t)ns;
    s->next = NULL;
    s->scm_nfiles = 0;
    s->ext = NULL;
    s->ext_len = 0;
    s->cg = NULL;
    s->cred_pid = 0;
    s->cred_uid = s->cred_gid = 0;
    s->cred_tick = 0;
    s->nl_portid = s->nl_group = 0;
    s->unix_src_len = 0;
    return s;
}

skb_t *skb_alloc_big(uint32_t cap)
{
    skb_t *s = skb_alloc();
    if (!s) return NULL;
    if (cap <= SKB_DATA_MAX) return s;
    uint32_t total = SKB_HEADROOM + cap;
    s->ext = kmalloc(total);
    if (!s->ext) { kfree(s); return NULL; }
    s->ext_len = total;
    s->data = s->ext + SKB_HEADROOM;   /* same headroom semantics as buf[] */
    return s;
}

/* Files passed with SCM_RIGHTS ride in the skb until recvmsg takes them. An skb
 * that goes any other way (its socket closed unread, read() took only the
 * bytes) closes them, as Linux's unix_destruct_scm does. Closing one can free a
 * socket whose queue holds more passed files, so they go through one list
 * drained in a loop, not by recursion: sockets nested in each other's queues
 * thousands deep would otherwise overflow the kernel stack. Whoever finds the
 * list being drained leaves its skb there for the drainer. */
static spinlock_t scm_lock = SPINLOCK_INIT;
static skb_t     *scm_pending;
static int        scm_draining;

static void skb_release(skb_t *skb)
{
    cgroup_file_release(skb->cg, SKB_TRUESIZE(skb));
    if (skb->ext) kfree(skb->ext);
    kfree(skb);
}

static void skb_free_scm(skb_t *skb)
{
    uint64_t f = spin_lock_irq(&scm_lock);
    skb->next = scm_pending;
    scm_pending = skb;
    if (scm_draining) { spin_unlock_irq(&scm_lock, f); return; }
    scm_draining = 1;
    while ((skb = scm_pending) != NULL) {
        scm_pending = skb->next;
        spin_unlock_irq(&scm_lock, f);
        unix_inflight_del(skb->scm_files, skb->scm_nfiles);
        for (int i = 0; i < skb->scm_nfiles; i++) fput((vfs_file_t *)skb->scm_files[i]);
        skb->scm_nfiles = 0;
        skb_release(skb);
        f = spin_lock_irq(&scm_lock);
    }
    scm_draining = 0;
    spin_unlock_irq(&scm_lock, f);
}

void skb_free(skb_t *skb)
{
    if (!skb) return;
    if (skb->scm_nfiles) skb_free_scm(skb);
    else skb_release(skb);
}

/* ── netdev registry (dynamic) ───────────────────────────── */

/* Every device of every namespace, for the walks that serve them all: the poller's and
 * the watcher's. A lookup goes by its namespace's own list (for_each_netdev). */
#define NETDEV_INIT_CAP 4
static netdev_t **devs;
static int        ndevs;
static int        devs_cap;
static spinlock_t devs_lock = SPINLOCK_INIT;   /* devs[] and the namespaces' lists; the poller reads bare */

static int lo_tx(netdev_t *dev, skb_t *skb);   /* defined below */

/* ── network namespaces ──────────────────────────────────── */

unix_bind_t init_unix_reg[UNIX_REG_FIRST];   /* init_net_ns's first table, never freed */
net_namespace_t init_net_ns = { .refcount = 1, .inum = 0xEFFFFFF9UL,   /* NET_NS_INIT_INO (Linux 6.18) */
                                .unix_reg = init_unix_reg, .unix_reg_cap = UNIX_REG_FIRST,
                                .ip6_cnf_all = IP6_CNF_INIT, .ip6_cnf_default = IP6_CNF_INIT };
static spinlock_t netns_lock = SPINLOCK_INIT;

net_namespace_t *current_net_ns(void)
{
    process_t *p = task_current();
    return (p && p->net_ns) ? p->net_ns : &init_net_ns;
}

int net_capable(net_namespace_t *ns, int cap)
{
    process_t *p = task_current();
    return capable_task(p, cap) || ns_capable_task(p, ns ? ns->owner : NULL, cap);
}

net_namespace_t *net_ns_get(net_namespace_t *ns)
{
    if (!ns) ns = &init_net_ns;
    if (ns != &init_net_ns) {
        uint64_t f = spin_lock_irq(&netns_lock);
        ns->refcount++;
        spin_unlock_irq(&netns_lock, f);
    }
    return ns;
}

/* another hold on a namespace found through a device in devs[], unless it is going */
static int net_ns_tryget(net_namespace_t *ns)
{
    uint64_t f = spin_lock_irq(&netns_lock);
    int alive = ns->refcount > 0;
    if (alive && ns != &init_net_ns) ns->refcount++;
    spin_unlock_irq(&netns_lock, f);
    return alive;
}

static void netdev_unregister(netdev_t *dev)
{
    uint64_t f = spin_lock_irq(&devs_lock);
    for (int i = 0; i < ndevs; i++)
        if (devs[i] == dev) {
            for (int j = i; j < ndevs - 1; j++) devs[j] = devs[j + 1];
            devs[ndevs - 1] = NULL;   /* the poller may still count to here */
            __atomic_store_n(&ndevs, ndevs - 1, __ATOMIC_RELEASE);
            dev->ifindex = 0;
            break;
        }
    spin_unlock_irq(&devs_lock, f);
    netdev_rx_claim(dev, 1);  /* what still waits there is net_ns_reap's */
    neighq_forget_dev(dev);   /* nothing held may leave through it later */
}

/* A dead namespace waits here for net_poll: its loopback is embedded in it, and
 * the poller may be inside that device, or on a dropped socket's way through this
 * very put. */
static net_namespace_t *ns_dying;

void net_rx_wake(void);

void net_ns_put(net_namespace_t *ns)
{
    if (!ns || ns == &init_net_ns) return;
    uint64_t f = spin_lock_irq(&netns_lock);
    int last = (--ns->refcount == 0);
    spin_unlock_irq(&netns_lock, f);
    if (last) {
        netdev_unregister(&ns->lo);   /* its private loopback */
        arp_forget_dev(&ns->lo);
        f = spin_lock_irq(&netns_lock);
        ns->dying_next = ns_dying;
        ns_dying = ns;
        spin_unlock_irq(&netns_lock, f);
        net_rx_wake();
    }
}

/* net_poll only: the one walker that holds device pointers across calls */
static void net_ns_reap(void)
{
    uint64_t f = spin_lock_irq(&netns_lock);
    net_namespace_t *ns = ns_dying;
    ns_dying = NULL;
    spin_unlock_irq(&netns_lock, f);
    while (ns) {
        net_namespace_t *next = ns->dying_next;
        skb_t *skb;
        while ((skb = netdev_rx_dequeue(&ns->lo)) != NULL) skb_free(skb);
        if (ns->owner) user_ns_put(ns->owner);
        ipv6_conf_free(&ns->lo);
        route6_free(ns);
        kfree(ns->unix_reg);
        kfree(ns);
        ns = next;
    }
}

net_namespace_t *net_ns_create(struct user_namespace *owner)
{
    net_namespace_t *ns = kmalloc(sizeof(*ns));
    if (!ns) return NULL;
    memset(ns, 0, sizeof(*ns));
    ns->unix_reg = kmalloc(UNIX_REG_FIRST * sizeof(unix_bind_t));
    if (!ns->unix_reg) { kfree(ns); return NULL; }
    memset(ns->unix_reg, 0, UNIX_REG_FIRST * sizeof(unix_bind_t));
    ns->unix_reg_cap = UNIX_REG_FIRST;
    ns->refcount = 1;
    ns->inum     = ns_inum_alloc();
    ns->owner = user_ns_get(owner);
    /* IPv4's all/default settings are inherited from the first namespace, as
     * Linux does with net.core.devconf_inherit_init_net at 0 (LTP clone09) */
    ns->conf_all_tag     = init_net_ns.conf_all_tag;
    ns->conf_default_tag = init_net_ns.conf_default_tag;
    ns->lo.conf_tag      = ns->conf_default_tag;
    ns->ip6_cnf_all      = init_net_ns.ip6_cnf_all;   /* and IPv6's, the same way */
    ns->ip6_cnf_default  = init_net_ns.ip6_cnf_default;
    /* down and without an address, as Linux's: root (bwrap, systemd, ip) adds
     * 127.0.0.1/8 and sets it up, or just sets it up (net_set_admin_up) */
    memcpy(ns->lo.name, "lo", 3);
    ns->lo.admin_down = 1;
    ns->lo.tx      = lo_tx;
    ns->lo.rx_lock = (spinlock_t)SPINLOCK_INIT;
    ns->lo.net_ns  = ns;
    net_register(&ns->lo);
    return ns;
}

/* The first free PREFIX<n> of the namespace the drivers register in ("eth0",
 * "eth1", ...), as Linux's dev_alloc_name: a NIC is numbered by what is there
 * already, whichever driver that came from. */
void netdev_alloc_name(netdev_t *dev, const char *prefix)
{
    for (unsigned n = 0;; n++) {
        char want[sizeof(dev->name)];
        char dig[10];
        size_t w = strlen(prefix), nd = 0;
        for (unsigned v = n; nd == 0 || v; v /= 10) dig[nd++] = (char)('0' + v % 10);
        if (w + nd >= sizeof(want)) return;            /* no such name fits: the driver's own stays */
        memset(want, 0, sizeof(want));
        memcpy(want, prefix, w);
        while (nd) want[w++] = dig[--nd];
        int used = 0;
        for_each_netdev(o, &init_net_ns) used |= !strcmp(o->name, want);
        if (used) continue;
        memcpy(dev->name, want, sizeof(want));
        return;
    }
}

/* A name root may ask for, as on Linux: 1 to 15 characters, none of them a '/',
 * a ':' or white space, and neither "." nor "..". A '%' is there once, as "%d",
 * for a number of the kernel's choice; its place, or -1 without one, or -EINVAL. */
static int netdev_name_check(const char *n)
{
    int len = (int)strlen(n), at = -1;
    if (!len || len >= IFNAMSIZ || !strcmp(n, ".") || !strcmp(n, "..")) return -EINVAL;
    for (int i = 0; i < len; i++) {
        if (n[i] == '/' || n[i] == ':' || n[i] == ' ' || (n[i] >= '\t' && n[i] <= '\r')) return -EINVAL;
        if (n[i] != '%') continue;
        if (at >= 0 || n[i + 1] != 'd') return -EINVAL;
        at = i;
    }
    return at;
}

/* want with k in place of its "%d" at at; 0 when that is too long */
static int netdev_name_number(char out[IFNAMSIZ], const char *want, int at, unsigned k)
{
    char dig[10];
    size_t nd = 0, w = (size_t)at, rest = strlen(want + at + 2);
    for (unsigned v = k; nd == 0 || v; v /= 10) dig[nd++] = (char)('0' + v % 10);
    if (w + nd + rest >= IFNAMSIZ) return 0;
    memset(out, 0, IFNAMSIZ);
    memcpy(out, want, w);
    while (nd) out[w++] = dig[--nd];
    memcpy(out + w, want + at + 2, rest);
    return 1;
}

/* the device of ns called n, or NULL. Caller holds devs_lock. */
static netdev_t *netdev_named(const net_namespace_t *ns, const char *n)
{
    for_each_netdev(d, ns) if (!strcmp(d->name, n)) return d;
    return NULL;
}

/* Another name for dev: udev calls every card by its place in the machine
 * ("enp3s0"), and the configuration of an installed system knows it by that.
 * The device may be in use meanwhile, as on Linux since 6.2. Names are read
 * without devs_lock elsewhere: one read during the change may be a mix of both,
 * but it always ends (the last byte is zero in either). */
int net_rename(netdev_t *dev, const char *want)
{
    int at = netdev_name_check(want), r = 0;
    if (at < -1) return at;
    char to[IFNAMSIZ] = { 0 }, old[IFNAMSIZ];
    if (at < 0) memcpy(to, want, strlen(want));
    uint64_t f = spin_lock_irq(&devs_lock);
    memcpy(old, dev->name, sizeof old);
    if (at < 0) {
        netdev_t *o = netdev_named(dev->net_ns, to);
        if (o && o != dev) r = -EEXIST;
    } else {
        unsigned k = 0;
        do if (!netdev_name_number(to, want, at, k++)) { r = -EINVAL; break; }   /* no room for more digits */
        while (netdev_named(dev->net_ns, to));
    }
    int same = !strcmp(old, to);
    if (!r && !same) {
        memcpy(dev->name, to, sizeof to);
        dev->renamed = 1;
    }
    spin_unlock_irq(&devs_lock, f);
    if (r || same) return r;
    kprintf(KERN_INFO "%s: renamed from %s\n", to, old);
    sysfs_net_moved(dev, old);     /* udev goes on with its rules under the new name */
    netlink_link_notify(dev);
    return 0;
}

void net_register(netdev_t *dev)
{
    /* every device but loopback gets an EUI-64 link-local (fe80::); a real NIC
     * also picks up a global address later via SLAAC. Loopback has ::1 alone,
     * as Linux's: a hidden link-local on it was a source for ::1 with lo down */
    if (!netdev_is_loopback(dev) && !in6_is_ll(&dev->ip6_ll))
        ipv6_linklocal_from_mac(dev->mac, &dev->ip6_ll);
    if (dev->poll) memcpy(dev->perm_mac, dev->mac, sizeof(dev->perm_mac));   /* hardware */

    uint64_t df = spin_lock_irq(&devs_lock);
    if (ndevs >= devs_cap) {
        int nc = devs_cap ? devs_cap * 2 : NETDEV_INIT_CAP;
        netdev_t **nb = kmalloc((size_t)nc * sizeof(netdev_t *));
        if (!nb) { spin_unlock_irq(&devs_lock, df); return; }
        /* the old array is not freed: the poller may be walking it */
        if (devs) memcpy(nb, devs, (size_t)ndevs * sizeof(netdev_t *));
        __atomic_store_n(&devs, nb, __ATOMIC_RELEASE);
        devs_cap = nc;
    }
    if (!dev->net_ns) dev->net_ns = &init_net_ns;   /* whoever loads the driver, as Linux */
    if (dev != &dev->net_ns->lo) dev->conf_tag = dev->net_ns->conf_default_tag;   /* a new device: its namespace's default */
    dev->ip6_cnf = dev->net_ns->ip6_cnf_default;
    if (dev == &dev->net_ns->lo) dev->ip6_cnf.use_tempaddr = -1;   /* as Linux's loopback */
    if (dev->ip6_cnf.disable_ipv6) {       /* born with IPv6 off: no address of it */
        memset(&dev->ip6_ll, 0, sizeof(dev->ip6_ll));
        if (dev == &dev->net_ns->lo) memset(&dev->ip6, 0, sizeof(dev->ip6));
    }
    /* a number of its own, which stays when others go: a place in the table
     * would hand a device's number to the next one. lo is 1, as on Linux. */
    net_namespace_t *ns = dev->net_ns;
    if (dev == &ns->lo) dev->ifindex = 1;
    else dev->ifindex = ns->last_ifindex < 1 ? 2 : ns->last_ifindex + 1;
    if (dev->ifindex > ns->last_ifindex) ns->last_ifindex = dev->ifindex;
    /* whole before anybody can see it */
    dev->ns_next = NULL;
    netdev_t **end = &ns->devs;
    while (*end) end = &(*end)->ns_next;
    __atomic_store_n(end, dev, __ATOMIC_RELEASE);
    devs[ndevs] = dev;
    __atomic_store_n(&ndevs, ndevs + 1, __ATOMIC_RELEASE);
    spin_unlock_irq(&devs_lock, df);
    route4_sync_dev(dev);   /* an address it already has is routed at once */
    netconsole_attach(dev);
    kprintf(KERN_INFO "net: registered %s ip=%u.%u.%u.%u mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
        dev->name,
        (dev->ip >> 24) & 0xff, (dev->ip >> 16) & 0xff,
        (dev->ip >>  8) & 0xff,  dev->ip & 0xff,
        dev->mac[0], dev->mac[1], dev->mac[2],
        dev->mac[3], dev->mac[4], dev->mac[5]);
}

netdev_t *net_dev_in(net_namespace_t *ns, int idx)
{
    for_each_netdev(d, ns) if (idx-- == 0) return d;
    return NULL;
}

netdev_t *net_dev(int idx) { return net_dev_in(current_net_ns(), idx); }

int net_ifindex(const netdev_t *dev) { return dev->ifindex; }

netdev_t *net_dev_by_index(net_namespace_t *ns, int ifindex)
{
    if (ifindex > 0) for_each_netdev(d, ns) if (d->ifindex == ifindex) return d;
    return NULL;
}

/* the device of namespace ns that has address ip: a router's own addresses on
 * its other links are its, not to be forwarded */
netdev_t *net_dev_by_ip_in(net_namespace_t *ns, uint32_t ip)
{
    for_each_netdev(d, ns) if (d->ip == ip) return d;
    return NULL;
}

/* ── RX queue ────────────────────────────────────────────── */

void netdev_rx_drop(netdev_t *dev)
{
    atomic_fetch_add64(&dev->rx_dropped, 1);
}

void netdev_count_tx(netdev_t *dev, uint32_t len)
{
    atomic_fetch_add64(&dev->tx_packets, 1);
    atomic_fetch_add64(&dev->tx_bytes, len);
}

/* A frame waits in dev's queue for its driver to be run. Here and now if this
 * task may; with a lock held, when the send has let go of it (net_tx_flush);
 * from an interrupt (a retransmission), by the net thread. */
static void netdev_flush_soon(netdev_t *dev)
{
    if (domain_enterable()) { dev->flush(dev); return; }
    __atomic_store_n(&dev->tx_due, 1, __ATOMIC_RELEASE);
    process_t *t = task_current();
    if (!t || !t->pid || in_irq_ctx()) net_rx_wake();
    else if (t->net_tx_due < 255) t->net_tx_due++;
}

int netdev_tx(netdev_t *dev, skb_t *skb)
{
    if (dev->admin_down) {                /* root took it down: nothing leaves */
        skb_free(skb);
        atomic_fetch_add64(&dev->tx_dropped, 1);
        return -ENETDOWN;
    }
    uint32_t len = skb->len;              /* dev->tx frees the skb */
    if (packet_socks) sock_packet_deliver_out(dev, skb->data, (uint16_t)skb->len);   /* tcpdump's outgoing */
    int rc = dev->tx(dev, skb);
    if (rc < 0) atomic_fetch_add64(&dev->tx_dropped, 1);
    else        netdev_count_tx(dev, len);
    if (rc >= 0 && dev->flush) netdev_flush_soon(dev);
    return rc;
}

/* The devices with a flush(). Not found through devs[]: a device that leaves it is
 * freed once the poller's walk is over, and senders walk here beside the poller. */
static netdev_t *flushers;

void netdev_set_flush(netdev_t *dev, int (*flush)(netdev_t *))
{
    uint64_t f = spin_lock_irq(&devs_lock);
    dev->flush_next = flushers;
    __atomic_store_n(&dev->flush, flush, __ATOMIC_RELEASE);
    __atomic_store_n(&flushers, dev, __ATOMIC_RELEASE);
    spin_unlock_irq(&devs_lock, f);
}

static void net_tx_flush_all(void)
{
    task_current()->net_tx_due = 0;
    for (netdev_t *d = __atomic_load_n(&flushers, __ATOMIC_ACQUIRE); d; d = d->flush_next)
        if (d->tx_due && __atomic_exchange_n(&d->tx_due, 0, __ATOMIC_ACQ_REL)) d->flush(d);
}

void net_tx_flush(void)
{
    if (task_current()->net_tx_due) net_tx_flush_all();
}

/* A frame to one of our own addresses: it turns round here without a driver.
 * The taps see it leave (PACKET_OUTGOING) as netdev_tx would show them, then
 * arrive. */
void netdev_loop(netdev_t *dev, skb_t *skb)
{
    if (packet_socks) sock_packet_deliver_out(dev, skb->data, (uint16_t)skb->len);
    skb->looped = 1;
    netdev_rx_enqueue(dev, skb);
}

/* Frames turned round here that wait for net_poll, on any device: what a send that
 * receives its own (net_lo_drain) has to see gone. A NIC's own are the RX thread's. */
static volatile uint32_t rx_looped_all;

static void rx_looped_add(netdev_t *dev, int n)   /* dev->rx_lock is held */
{
    dev->rx_looped += (uint32_t)n;
    if (!dev->rx_claimed) atomic_fetch_add32(&rx_looped_all, (uint32_t)n);
}

void netdev_rx_claim(netdev_t *dev, int on)
{
    uint64_t f = spin_lock_irq(&dev->rx_lock);
    if (dev->rx_claimed != on)
        atomic_fetch_add32(&rx_looped_all, on ? -dev->rx_looped : dev->rx_looped);
    dev->rx_claimed = on;
    spin_unlock_irq(&dev->rx_lock, f);
}

void netdev_rx_enqueue(netdev_t *dev, skb_t *skb)
{
    atomic_fetch_add64(&dev->rx_packets, 1);
    atomic_fetch_add64(&dev->rx_bytes, skb->len);
    skb->next = NULL;
    int looped = skb->looped;   /* once queued it is the poller's */
    uint64_t f = spin_lock_irq(&dev->rx_lock);
    if (dev->rx_tail) dev->rx_tail->next = skb;
    else              dev->rx_head = skb;
    dev->rx_tail = skb;
    if (looped) rx_looped_add(dev, 1);
    spin_unlock_irq(&dev->rx_lock, f);
    /* a loopback frame of a send that drains after itself: no RX thread hop.
     * Through the thread a 1-byte TCP round trip was 4 switches, 28 us under
     * KVM against Linux's 13 us bare; Linux runs it in the
     * sender's softirq. */
    process_t *p = looped ? task_current() : NULL;
    if (p && p->net_lo_inline) { p->net_lo_pending = 1; return; }
    net_rx_wake();   /* event-driven: process now (TCP state machine is lock-serialised) */
}

static void net_poll_run(int hw);
static volatile int net_poll_busy;   /* defined with net_poll_run below */

void net_lo_drain(void)
{
    process_t *p = task_current();
    if (!p || !p->net_lo_pending) return;
    /* what the drain itself sends back (the peer's ACK) is drained here too */
    uint8_t was = p->net_lo_inline;
    p->net_lo_inline = 1;
    /* The send returns with its frames received, as Linux runs them in the
     * sender's softirq. When another runner held the queues (the RX thread on
     * another CPU), net_poll_run returned at once and the send returned with its
     * data still queued: the peer's ACK could come first, and an edge-triggered
     * epoll saw EPOLLOUT alone where Linux shows EPOLLIN|EPOLLOUT (test_epolletsock
     * failed 27 of 200 on Casper). Wait for that runner, then run again, until
     * the queues are empty; bounded, so a runner that sleeps cannot hold the
     * send (the RX thread takes what is left). */
    uint64_t give_up = mono_ns() + 20000000ULL;   /* 20 ms */
    for (;;) {
        p->net_lo_pending = 0;
        net_poll_run(0);
        if (!p->net_lo_pending && !__atomic_load_n(&rx_looped_all, __ATOMIC_ACQUIRE) && !net_poll_busy) break;
        if (mono_ns() > give_up) break;
        if (net_poll_busy) cond_resched();   /* the other runner is at it */
    }
    p->net_lo_inline = was;
    /* a drain running on another CPU may have finished its queues before ours
     * went in; then net_poll returned at its busy guard: the thread takes it */
    if (__atomic_load_n(&rx_looped_all, __ATOMIC_ACQUIRE)) net_rx_wake();
}

skb_t *netdev_rx_dequeue(netdev_t *dev)
{
    uint64_t f = spin_lock_irq(&dev->rx_lock);
    skb_t *s = dev->rx_head;
    if (s) {
        dev->rx_head = s->next;
        if (!dev->rx_head) dev->rx_tail = NULL;
        s->next = NULL;
        if (s->looped) rx_looped_add(dev, -1);
    }
    spin_unlock_irq(&dev->rx_lock, f);
    return s;
}

/* ── poll ────────────────────────────────────────────────── */

/* Single-runner guard: net_poll is called from the RX thread, the idle loop,
 * and a few syscall retry loops. Letting two CPUs run the receive path at once
 * races on per-socket TCP state (snd_una/rcv_nxt/queues). Serialise it — a
 * second caller returns immediately and the running drain, which loops until
 * the queues are empty, picks up whatever it enqueued. */
static spinlock_t net_poll_lock = SPINLOCK_INIT;
static volatile int net_poll_busy;
static int net_poll_owed;   /* a round of the devices was asked for while another ran (net_poll_lock) */

/* Packets of one device in one round. The next device has its turn then, and this
 * one's ring is looked at again before it is full. */
#define NET_ROUND 256

/* hw: also the devices' own poll hooks and the dead-namespace reaper. A send's
 * loopback drain only wants the queues: a real NIC's poll costs more than the
 * round trip it serves (measured on bare metal). */
/* Who hands on a device's packets now. What it sends meanwhile are answers, an ACK for
 * every few of them, and a driver with tx_tell() leaves those on its ring: its card is
 * told once for all, when the packets are through. Told of each, a virtio card took
 * more of the CPU than the packets did. Everybody else's frame is told of at once, and
 * so is one that an interrupt sends, whomever it came upon. */
static process_t *volatile net_answering;
static int net_answers_held;   /* that task's alone */

int net_tx_hold(void)
{
    process_t *me = task_current();
    if (!me || net_answering != me || in_irq_ctx()) return 0;
    net_answers_held = 1;
    return 1;
}

static void net_poll_run(int hw)
{
    uint64_t f = spin_lock_irq(&net_poll_lock);
    if (net_poll_busy) {
        net_poll_owed |= hw;
        spin_unlock_irq(&net_poll_lock, f);
        return;
    }
    net_poll_busy = 1;
    spin_unlock_irq(&net_poll_lock, f);
    int more = 0;

    /* A device leaves devs[] while this walks it, but is only freed by the reaper
     * below. One that moved down past i has its turn in the next round, which its
     * frames or the dead namespace have asked for. */
    for (int i = 0; i < __atomic_load_n(&ndevs, __ATOMIC_ACQUIRE); i++) {
        netdev_t *dev = __atomic_load_n(&__atomic_load_n(&devs, __ATOMIC_ACQUIRE)[i], __ATOMIC_ACQUIRE);
        if (!dev) continue;
        if (hw && dev->poll) dev->poll(dev);

        if (dev->rx_claimed) continue;
        skb_t *skb;
        int left = NET_ROUND;
        net_answering = task_current();
        while (left > 0 && (skb = netdev_rx_dequeue(dev)) != NULL) {
            left--;
            if (dev->admin_down) { skb_free(skb); continue; }   /* nothing arrives either */
            eth_rx(dev, skb);
        }
        net_answering = NULL;
        if (!left) more = 1;
        if (net_answers_held) {        /* on this device or another one */
            net_answers_held = 0;
            for (int j = 0; j < __atomic_load_n(&ndevs, __ATOMIC_ACQUIRE); j++) {
                netdev_t *d = __atomic_load_n(&__atomic_load_n(&devs, __ATOMIC_ACQUIRE)[j], __ATOMIC_ACQUIRE);
                if (d && d->tx_tell) d->tx_tell(d);
            }
        }
    }
    if (hw) net_ns_reap();

    f = spin_lock_irq(&net_poll_lock);
    net_poll_busy = 0;
    int owed = net_poll_owed;
    net_poll_owed = 0;
    spin_unlock_irq(&net_poll_lock, f);
    /* A device that interrupts once and then waits to be polled raises no other
     * interrupt for the round it was refused here: the thread runs it now, and
     * what a full round has left. */
    if (owed || more) net_rx_wake();
}

void net_poll(void) { net_poll_run(1); }

/* ── event-driven RX softirq thread ──────────────────────────
 * RX runs in a dedicated kernel thread woken the instant a packet is enqueued,
 * instead of waiting for the idle loop's 100Hz net_poll — this is what lifts
 * loopback/LAN throughput. Safe now that the TCP state machine is serialised by
 * tcp_lock: the thread's tcp_rx can't clobber a concurrent close()/send(). */
static wait_queue_t net_rx_wait = WAIT_QUEUE_INIT;     /* the thread, asleep */
static volatile int net_rx_pending;                    /* a round is due (net_rx_lock) */
static spinlock_t  net_rx_lock = SPINLOCK_INIT;

void net_rx_wake(void)
{
    uint64_t f = spin_lock_irq(&net_rx_lock);
    int was = net_rx_pending;
    net_rx_pending = 1;
    spin_unlock_irq(&net_rx_lock, f);
    if (!was) wake_up(&net_rx_wait);   /* else it was woken for it, or has not slept since */
}

static void net_link_thread(void);   /* carrier hotplug watcher, defined below */

/* Work for the net thread (net_thread_run): one at a time */
static mutex_t net_work_lock = MUTEX_INIT;
static struct { int (*volatile fn)(void *); void *arg; int ret; } net_work;

int net_thread_run(int (*fn)(void *), void *arg)
{
    mutex_lock(&net_work_lock);
    net_work.arg = arg;
    __atomic_store_n(&net_work.fn, fn, __ATOMIC_RELEASE);
    net_rx_wake();
    while (__atomic_load_n(&net_work.fn, __ATOMIC_ACQUIRE)) task_sleep_until(kernel_ticks + 1);
    int r = net_work.ret;
    mutex_unlock(&net_work_lock);
    return r;
}

/* No poll runs meanwhile: this holds the place of one */
static void net_work_run(void)
{
    if (!__atomic_load_n(&net_work.fn, __ATOMIC_ACQUIRE)) return;
    for (;;) {
        uint64_t f = spin_lock_irq(&net_poll_lock);
        int busy = net_poll_busy;
        net_poll_busy = 1;
        spin_unlock_irq(&net_poll_lock, f);
        if (!busy) break;
        task_sleep_until(kernel_ticks + 1);
    }
    net_work.ret = net_work.fn(net_work.arg);
    uint64_t f = spin_lock_irq(&net_poll_lock);
    net_poll_busy = 0;
    spin_unlock_irq(&net_poll_lock, f);
    __atomic_store_n(&net_work.fn, NULL, __ATOMIC_RELEASE);
}

static void net_rx_thread(void)
{
    stack_check();   /* every kernel thread starts this way (arch_context_init) */
    for (;;) {
        /* what is asked for from here on is for the next round */
        uint64_t f = spin_lock_irq(&net_rx_lock);
        net_rx_pending = 0;
        spin_unlock_irq(&net_rx_lock, f);
        net_work_run();
        net_poll();
        net_tx_flush_all();   /* answers to what came in, and frames an interrupt or a sleeper left */
        f = spin_lock_irq(&net_rx_lock);
        if (net_rx_pending) {
            spin_unlock_irq(&net_rx_lock, f);
            /* Packets can come without end. This thread has its turn as any other
             * task has, and wakes for those who wait for them do not shorten it. */
            if (task_current()->ticks_remaining <= 0) cond_resched();
            continue;
        }
        /* Poll again in ~10ms even without an RX interrupt. The Pi's genet is
         * poll-driven, and once the scheduler takes over the boot CPU stops
         * running the net_poll idle loop — so userspace sitting at a shell
         * prompt would never drain the RX ring and it fills with the network's
         * background broadcast traffic, stalling RX. The flag is looked at under
         * the lock the queue takes over: a wake cannot fall between the look and
         * the sleep, where a card that interrupts once would wait for the 10 ms. */
        sleep_on_locked_until(&net_rx_wait, &net_rx_lock, f, kernel_ticks + TIMER_HZ / 100);
    }
}

/* ── loopback device ─────────────────────────────────────── */

/* The loopback netdev "lo" (127.0.0.1) is always present, with no hardware
 * behind it: ip_tx already redirects frames addressed to 127/8 (or our own IP)
 * back into the receive path, so lo's tx just enqueues. Having lo guarantees
 * there is always at least one device — a socket never ends up with a NULL
 * dev — and lets 127.0.0.1 work even with no NIC. */
/* Test-only packet loss injector: with `netdrop=N` on the cmdline, drop 1 in N
 * loopback frames so retransmit / reassembly / SACK can be exercised in QEMU,
 * which otherwise never loses or reorders. Zero (default) = off. */
int net_drop_n = 0;

int net_drop_hit(void)
{
    static uint32_t c;
    return net_drop_n && ++c % (uint32_t)net_drop_n == 0;
}

static int lo_tx(netdev_t *dev, skb_t *skb)
{
    if (net_drop_hit()) { skb_free(skb); return 0; }  /* "lost" */
    skb->looped = 1;
    netdev_rx_enqueue(dev, skb);
    return 0;
}

/* Default device for a new socket, before it has a destination: a usable NIC
 * with an address if one exists, else loopback. Sending re-routes per packet
 * (net_route_dev); this only gives the socket a device to start from. */
netdev_t *net_default_dev(net_namespace_t *ns)
{
    for_each_netdev(d, ns) if (!netdev_is_loopback(d) && d->ip && netdev_usable(d)) return d;
    for_each_netdev(d, ns) if (!netdev_is_loopback(d)) return d;
    return &ns->lo;   /* a namespace always has its own loopback */
}

/* Egress device for a destination: the routing table's choice (route.c).
 * 127/8 goes out the loopback device so the source address is 127.0.0.1 too.
 * No route gives the loopback device, which callers read as "unreachable". */
netdev_t *net_route_dev(net_namespace_t *ns, uint32_t dst_ip, netdev_t *oif)
{
    uint32_t nh;
    netdev_t *d = route4_lookup(ns, dst_ip, oif, &nh);
    return d ? d : &ns->lo;
}

/* IPv6 has no table yet: the bound device, else the default one */
netdev_t *net_route_dev6(net_namespace_t *ns, const in6_addr_t *dst, netdev_t *oif)
{
    if (in6_eq(dst, &in6addr_loopback)) return &ns->lo;   /* ipv6_reachable decides */
    if (oif) return oif;
    /* an address of ours: the device holding it loops it back (one root
     * added to lo, or to a device that is not the default one) */
    netdev_t *own = ipv6_addr_dev(ns, dst);
    if (own) return own;
    netdev_t *d = route6_lookup(ns, dst, NULL, NULL);
    return d ? d : net_default_dev(ns);   /* none: ipv6_reachable says so */
}

/* `ip link set dev X up|down` (SIOCSIFFLAGS, RTM_NEWLINK). Down: every route
 * through the device goes and its traffic stops both ways. Up: its connected
 * route and DHCP default come back (route4_sync_dev); root's own routes do
 * not, as on Linux. A device with a carrier watcher is marked carrier-less so
 * the watcher looks again and renews the lease: the cable may have moved.
 * Loopback cannot be taken down: half the system talks to itself through it. */
void ipv6_autoconf_forget(netdev_t *d, const char *why)
{
    if (d == &d->net_ns->lo) return;
    int had = !in6_is_unspec(&d->ip6) || d->ip6_has_router;
    memset(&d->ip6, 0, sizeof(d->ip6));
    d->ip6_has_router = 0;
    d->ip6_valid_until = d->ip6_router_until = 0;
    if (had) kprintf(KERN_INFO "net: %s ipv6 autoconfiguration dropped (%s)\n", d->name, why);
}

void ipv6_autoconf_expire(netdev_t *d)
{
    ipv6_addr_expire(d);
    if (d->ip6_valid_until && kernel_ticks >= d->ip6_valid_until) {
        memset(&d->ip6, 0, sizeof(d->ip6));
        d->ip6_valid_until = 0;
        kprintf(KERN_INFO "net: %s ipv6 address lifetime ended\n", d->name);
    }
    if (d->ip6_router_until && kernel_ticks >= d->ip6_router_until) {
        d->ip6_has_router = 0;
        d->ip6_router_until = 0;
        kprintf(KERN_INFO "net: %s ipv6 default router lifetime ended\n", d->name);
    }
}

void ipv6_dev_set_disabled(netdev_t *d, int disable)
{
    int lo = d == &d->net_ns->lo;
    if (!disable == !d->ip6_cnf.disable_ipv6) { d->ip6_cnf.disable_ipv6 = disable; return; }
    d->ip6_cnf.disable_ipv6 = disable;
    if (disable) {
        ipv6_conf_free(d);                        /* root's addresses */
        route6_flush_dev(d);                      /* and routes */
        ipv6_autoconf_forget(d, "ipv6 disabled"); /* SLAAC's, the default router */
        memset(&d->ip6_ll, 0, sizeof(d->ip6_ll));
        if (lo) memset(&d->ip6, 0, sizeof(d->ip6));   /* ::1 */
        return;
    }
    if (lo) { if (!d->admin_down) d->ip6 = in6addr_loopback; return; }   /* down: on the way up */
    d->ip6_ll_noroute = 0;                        /* fe80::/64 is the link's again */
    if (d->addr_gen_mode != 1)                    /* IN6_ADDR_GEN_MODE_NONE: root makes its own */
        ipv6_linklocal_from_mac(d->mac, &d->ip6_ll);
    if (netdev_usable(d)) ndp_send_rs(d);
}

int netdev_is_loopback(const netdev_t *d) { return d == &d->net_ns->lo; }

netdev_t *net_local4(net_namespace_t *ns, uint32_t ip)
{
    netdev_t *d;
    for (int i = 0; (d = net_dev_in(ns, i)); i++) {
        if (!d->ip) continue;   /* set down, it keeps them, as Linux: what it sends is dropped */
        if (d->ip == ip) return d;
        if (netdev_is_loopback(d) && (ip & d->mask) == (d->ip & d->mask)) return d;
    }
    return NULL;
}

int net_unreachable4(const netdev_t *d, uint32_t dst)
{
    return netdev_is_loopback(d) && net_local4(d->net_ns, dst) != d;
}

int net_lo6_reachable(net_namespace_t *ns)
{
    return !ns->lo.admin_down && ipv6_addr_owned(&ns->lo, &in6addr_loopback);
}

/* Linux's NETDEV_UP for a loopback device: 127.0.0.1/8 unless it has an IPv4
 * address already, ::1 unless IPv6 is off on it or root added it. Down keeps
 * the IPv4 address and drops the kernel's ::1 (addrconf_ifdown). */
static void net_loopback_admin(netdev_t *d, int up)
{
    if (!up) { memset(&d->ip6, 0, sizeof(d->ip6)); return; }
    if (!d->ip) { d->ip = 0x7f000001; d->mask = 0xff000000; d->static_ip = 1; }
    if (!d->ip6_cnf.disable_ipv6 && !ipv6_addr_owned(d, &in6addr_loopback)) d->ip6 = in6addr_loopback;
}

int net_set_admin_up(netdev_t *d, int up)
{
    if (up == !d->admin_down) return 0;
    d->admin_down = !up;
    if (netdev_is_loopback(d)) net_loopback_admin(d, up);
    if (d->admin) d->admin(d, up);   /* the driver's part: a radio on or off */
    if (up) {
        if (d->link_check) d->link_up = 0;   /* the watcher renews it all, RS included */
        else ndp_send_rs(d);                 /* none: ask the routers here at once */
        d->ip6_ll_noroute = 0;               /* fe80::/64 comes back, as Linux */
        route4_sync_dev(d);
    } else {
        route4_flush_dev(d);
        route6_flush_dev(d);                 /* root's IPv6 routes through it too */
        ipv6_autoconf_forget(d, "set down");
    }
    kprintf(KERN_INFO "%s: set %s by root\n", d->name, up ? "up" : "down");
    netlink_link_notify(d);
    return 0;
}

/* ── init ────────────────────────────────────────────────── */

void net_init(void)
{
    netdev_t *lo = &init_net_ns.lo;
    memcpy(lo->name, "lo", 3);
    lo->ip      = 0x7f000001;        /* 127.0.0.1 */
    lo->mask    = 0xff000000;        /* 127/8 */
    lo->ip6     = in6addr_loopback;  /* ::1 */
    lo->tx      = lo_tx;
    lo->rx_lock = (spinlock_t)SPINLOCK_INIT;
    lo->net_ns  = &init_net_ns;
    net_register(lo);
    arp_init();
    neighq_init();

    char db[16];
    if (cmdline_get("netdrop", db, sizeof(db))) {
        int n = 0;
        for (const char *p = db; *p >= '0' && *p <= '9'; p++) n = n * 10 + (*p - '0');
        net_drop_n = n;
    }

    proc_create("net_rx", net_rx_thread);     /* event-driven RX softirq */
    proc_create("net_link", net_link_thread); /* carrier hotplug watcher */
}

/* Point /etc/resolv.conf at the DHCP-supplied nameserver, replacing the static
 * default so name resolution follows the network we actually joined. This is
 * the root the kernel booted in (the initramfs): a root that init switches to
 * later never sees it and links its own /etc/resolv.conf to /proc/net/pnp. */
static void write_resolv_conf(uint32_t dns)
{

    char buf[40];
    int n = 0;
    for (const char *p = "nameserver "; *p; p++) buf[n++] = *p;
    for (int i = 0; i < 4; i++) {
        uint8_t v = (uint8_t)(dns >> (24 - i * 8));
        if (v >= 100) buf[n++] = '0' + v / 100;
        if (v >= 10)  buf[n++] = '0' + (v / 10) % 10;
        buf[n++] = '0' + v % 10;
        buf[n++] = (i < 3) ? '.' : '\n';
    }
    vfs_kernel_walk();
    vfs_unlink("/etc/resolv.conf");
    vfs_kernel_install("/etc/resolv.conf", buf, n);
    vfs_kernel_walked();
}

/* Who configures the NICs' addresses. Booted into a distribution's root (root=),
 * its network manager does, as on Linux, where the kernel takes no address unless
 * ip= asks: an address the kernel took first made NetworkManager call the device
 * externally managed and never finish, so NetworkManager-wait-online held the
 * boot for 60 s (Casper's Debian 12, 12-20). Without root= (Ranix's own
 * initramfs) nobody else will, so the kernel does. ip=dhcp|on|any|both and
 * ip=off|none say so either way, ip=ADDR[/PREFIX|/MASK[/GATEWAY]] gives eth0
 * that address. Drivers register their cards without one. Decided once, at the
 * first configuration. */
static int net_autoconf = -1;

/* a.b.c.d at *s, *s after it; 0, or -1 */
static int ip4_parse(const char **s, uint32_t *out)
{
    uint32_t a = 0;
    for (int i = 0; i < 4; i++) {
        uint32_t v = 0;
        int n = 0;
        if (i && *(*s)++ != '.') return -1;
        for (; **s >= '0' && **s <= '9' && n < 3; n++) v = v * 10 + (uint32_t)(*(*s)++ - '0');
        if (!n || v > 255) return -1;
        a = a << 8 | v;
    }
    *out = a;
    return 0;
}

/* ip=ADDR...: 1 and the address, 0 when ip= says anything else */
static int ip_cmdline(uint32_t *ip, uint32_t *mask, uint32_t *gw)
{
    char v[64];
    const char *p = v;
    *mask = 0xffffff00u;
    *gw = 0;
    if (!cmdline_get("ip", v, sizeof v) || ip4_parse(&p, ip) != 0) return 0;
    if (*p == '/') {
        const char *q = ++p;
        if (ip4_parse(&q, mask) == 0) p = q;
        else {
            uint32_t n = 0;
            while (*p >= '0' && *p <= '9' && n <= 32) n = n * 10 + (uint32_t)(*p++ - '0');
            if (n > 32) return 0;
            *mask = n ? ~0u << (32 - n) : 0;
        }
    }
    if (*p == '/' && (p++, ip4_parse(&p, gw) != 0)) return 0;
    return *p == '\0';
}

static int net_kernel_configures(void)
{
    if (net_autoconf >= 0) return net_autoconf;
    char v[64];
    if (cmdline_get("ip", v, sizeof v)) {
        net_autoconf = !(strcmp(v, "off") == 0 || strcmp(v, "none") == 0);
        uint32_t ip, mask, gw;
        if (strcmp(v, "dhcp") && strcmp(v, "on") && strcmp(v, "any") && strcmp(v, "both") && net_autoconf && !ip_cmdline(&ip, &mask, &gw))
            kprintf(KERN_WARN "net: ip=%s: only dhcp, on, any, both, off, none and ADDR/PREFIX/GATEWAY are known; taking dhcp\n", v);
    } else {
        net_autoconf = !rootfs_wanted();
    }
    if (!net_autoconf)
        kprintf(KERN_INFO "net: addresses left to the system's network manager (ip=dhcp to have the kernel take them)\n");
    return net_autoconf;
}

/* Configure one NIC: DHCPv4, or eth0's address from ip=, + IPv6
 * stateless autoconfig (RS → SLAAC). Reused by boot and the link watcher. */
static void net_dhcp_one(netdev_t *d, int can_sleep)
{
    if (!d || !d->poll || netdev_is_loopback(d)) return;
    if (!net_kernel_configures()) return;

    uint32_t dns = 0, ip, mask, gw;
    if (!d->static_ip && !d->ip && strcmp(d->name, "eth0") == 0 && ip_cmdline(&ip, &mask, &gw)) {
        d->gw = gw;
        net_addr4_set(d, ip, mask);
    }
    if (d->static_ip) {
        /* an address root gave is kept: Linux has no DHCP of its own either */
    } else if (dhcp_configure(d, &dns, can_sleep) == 0) {
        route4_sync_dev(d);   /* new lease: its subnet and gateway */
        /* Renew halfway: a router that reassigns an expired address cuts the
         * machine off while its own view of the network still looks fine. */
        uint32_t half = dhcp_last_lease ? dhcp_last_lease / 2 : 1800;
        d->renew_tick = kernel_ticks + (uint64_t)(half ? half : 60) * TIMER_HZ;
        d->dns = dns;   /* /proc/net/pnp: what a switched-to root reads */
        if (dns && !d->keep_dns) write_resolv_conf(dns);
    } else {
        kprintf(KERN_WARN "dhcp: %s no response, keeping %u.%u.%u.%u\n", d->name,
                (d->ip >> 24) & 0xff, (d->ip >> 16) & 0xff,
                (d->ip >> 8) & 0xff, d->ip & 0xff);
    }

    ndp_send_rs(d);
    uint64_t deadline = kernel_ticks + 3 * TIMER_HZ;   /* ~3s — a real router's RA can lag */
    while (kernel_ticks < deadline && in6_is_unspec(&d->ip6)) {
        if (can_sleep) task_sleep_until(kernel_ticks + 1);   /* net_rx is polling */
        else           net_poll();
    }
    if (!in6_is_unspec(&d->ip6))
        kprintf(KERN_INFO "net: %s slaac configured a global ipv6 address\n", d->name);
}

/* Configure every real NIC. Run after the drivers register and the VFS is up. */
volatile int net_boot_done;

void net_dhcp_all(void)
{
    for_each_netdev(d, &init_net_ns) {   /* where every NIC is */
        if (!d->poll || netdev_is_loopback(d)) continue;
        /* A device with a carrier watcher has no carrier until the watcher's
         * first round (within a second) finds one and configures it; one
         * without has one always. Taking every device as up showed a carrier
         * on a Wi-Fi interface that had joined nothing, to sysfs and
         * rtnetlink, until that round. link_check is the watcher's alone:
         * drivers keep link state in it, so it is not called from here. */
        d->link_up = d->link_check ? 0 : 1;
        /* an address a driver starts with (virtio's is the one QEMU's user network
         * gives) is what the kernel's own DHCP falls back to. A system with a
         * network manager gets its cards without one, as on Linux: on any other
         * network it is wrong, and so is the default route that came with it. */
        if (d->ip && !d->static_ip && !net_kernel_configures()) {
            d->ip = d->gw = d->mask = 0;
            route4_sync_dev(d);
        }
        /* A NIC with a carrier watcher (link_check) is configured by the net_link
         * thread, not here — doing both would run two net_dhcp_one at once and
         * race the driver's poll. NICs without link_check (e.g. virtio) have no
         * watcher, so configure them synchronously at boot. */
        if (!d->link_check) net_dhcp_one(d, 0);   /* boot path: must not sleep */
    }
    net_boot_done = 1;
}

/* The device at place *i of devs[] or the next whose namespace is not going, that
 * namespace held for the caller to put; NULL after the last. */
static netdev_t *netdev_next_held(int *i)
{
    netdev_t *d = NULL;
    uint64_t f = spin_lock_irq(&devs_lock);
    while (!d && *i < ndevs) {
        d = devs[(*i)++];
        if (!net_ns_tryget(d->net_ns)) d = NULL;
    }
    spin_unlock_irq(&devs_lock, f);
    return d;
}

/* Carrier watcher: link hotplug. A NIC driver exposes link_check(); on a
 * down→up transition (cable replugged) the address config is renewed (DHCP + RS/
 * SLAAC), on up→down the carrier is marked off. NICs without link_check are
 * assumed always-up and skipped. Runs in its own blockable thread (net_dhcp_one
 * polls), woken ~1 Hz by the deadline sweep. */
static void net_link_thread(void)
{
    for (;;) {
        task_sleep_until(kernel_ticks + TIMER_HZ);   /* ~1s */
        netdev_t *e;
        for (int i = 0; (e = netdev_next_held(&i)) != NULL; net_ns_put(e->net_ns)) ipv6_autoconf_expire(e);
        for_each_netdev(d, &init_net_ns) {
            if (!d->poll || !d->link_check || netdev_is_loopback(d)) continue;
            if (d->admin_down) continue;   /* root took it down: no DHCP, no events */
            int up = d->link_check(d);
            if (up && !d->link_up) {
                kprintf(KERN_INFO "%s: link up, renewing address configuration\n", d->name);
                d->link_up = 1;
                netlink_link_notify(d);
                /* maybe another network now: what the old routers taught goes,
                 * and the RS below learns this one's (none: no IPv6 here) */
                ipv6_autoconf_forget(d, "link up again");
                net_dhcp_one(d, 1);
            } else if (!up && d->link_up) {
                kprintf(KERN_WARN "%s: link down (carrier lost)\n", d->name);
                d->link_up = 0;
                netlink_link_notify(d);
            } else if (up && d->link_up && d->renew_tick && kernel_ticks >= d->renew_tick) {
                d->renew_tick = kernel_ticks + 60 * TIMER_HZ;   /* tries again in a minute */
                net_dhcp_one(d, 1);
            } else if (up && d->link_up && d->ip == 0 && kernel_ticks >= d->renew_tick) {
                d->renew_tick = kernel_ticks + 20 * TIMER_HZ;   /* an IPv6 address is no lease */
                /* link up but still unconfigured — boot config raced a slow first
                 * reply, or the DHCP server/router came up later. Keep retrying
                 * like a client daemon until we get an address. */
                net_dhcp_one(d, 1);
            }
        }
    }
}
