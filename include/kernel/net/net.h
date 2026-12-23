/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef _KERNEL_NET_NET_H
#define _KERNEL_NET_NET_H

#include <uapi/types.h>
#include <kernel/sync.h>
#include <kernel/config.h>
#include <kernel/lib/csum.h>

/* ── byte-order helpers ──────────────────────────────────── */

static inline uint16_t bswap16(uint16_t v) {
    return (uint16_t)((v >> 8) | (v << 8));
}
static inline uint32_t bswap32(uint32_t v) {
    return (v >> 24) | ((v >> 8) & 0xff00) | ((v << 8) & 0xff0000) | (v << 24);
}
/* network byte order is big-endian: a swap on a little-endian CPU, nothing on
 * a big-endian one. The compiler knows which, and folds the choice away. */
#define NET_BE (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
#define htons(x)  (NET_BE ? (uint16_t)(x) : bswap16((uint16_t)(x)))
#define ntohs(x)  htons(x)
#define htonl(x)  (NET_BE ? (uint32_t)(x) : bswap32((uint32_t)(x)))
#define ntohl(x)  htonl(x)

/* 128-bit IPv6 address in network byte order (see ipv6.h for helpers) */
typedef struct { uint8_t s6[16]; } in6_addr_t;

/* ── socket buffer ───────────────────────────────────────── */

/* Room to prepend the full header stack without underflowing buf[]: Ethernet
 * (14) + IP (20) + TCP with the largest option set we emit (20 + 40 = 60) = 94.
 * 128 leaves margin and keeps the buffer nicely aligned. */
#define SKB_HEADROOM  CONFIG_SKB_HEADROOM
#define SKB_DATA_MAX  CONFIG_SKB_DATA_MAX

typedef struct skb {
    uint8_t     buf[SKB_HEADROOM + SKB_DATA_MAX];
    uint8_t    *data;   /* current start of packet data */
    uint16_t    len;    /* bytes from data */
    /* large reassembled datagrams (> SKB_DATA_MAX) live in this heap buffer
     * instead of buf[]; data points into it. NULL for ordinary skbs. */
    uint8_t    *ext;
    uint32_t    ext_len;
    uint32_t    src_ip;     /* datagram source — for recvfrom on a UDP socket */
    in6_addr_t  src_ip6;    /* IPv6 datagram source */
    uint16_t    src_port;
    uint8_t     looped;     /* came back from this machine (loopback, own address) */
    /* IPv6 that came in, for IPV6_PKTINFO/IPV6_HOPLIMIT: set when ip6_info is
     * (the interface in ll_ifindex) */
    uint8_t     ip6_info;
    uint8_t     hop_limit;
    in6_addr_t  dst_ip6;
    int32_t     tstamp_nsec;    /* CLOCK_REALTIME when it was made: arrival for a */
    int64_t     tstamp_sec;     /* received packet, the send for AF_UNIX (SO_TIMESTAMP) */
    struct skb *next;
    /* SCM_RIGHTS: in-flight passed files (AF_UNIX fd-passing) */
#define SKB_SCM_MAX CONFIG_SKB_SCM_MAX
    void       *scm_files[SKB_SCM_MAX];
    uint8_t     scm_nfiles;
    void       *cg;         /* cgroup paying while it waits in a receive queue */
    /* AF_UNIX sender, for SCM_CREDENTIALS when the receiver set SO_PASSCRED */
    int32_t     cred_pid;
    uint32_t    cred_uid, cred_gid;
    uint64_t    cred_tick;      /* when it was sent: SCM_PIDFD names no later process */
    /* AF_NETLINK: the sending port (0: the kernel) and the multicast group it
     * went to (0: unicast), for recvmsg's sockaddr_nl */
    uint32_t    nl_portid, nl_group;
    /* AF_UNIX datagram: the sender's bound name, for recvfrom (0: unbound) */
    uint8_t     unix_src_len;
    char        unix_src[108];
    /* AF_PACKET: what recvfrom's sockaddr_ll says about the frame */
    uint16_t    ll_proto;       /* ethertype, network order */
    uint8_t     ll_pkttype;     /* PACKET_HOST, _BROADCAST, _MULTICAST, _OTHERHOST */
    uint8_t     ll_loop;        /* came in on a loopback device */
    int32_t     ll_ifindex;
    uint8_t     ll_src[6];
} skb_t;

#define SKB_TRUESIZE(skb) ((long)sizeof(skb_t) + (long)(skb)->ext_len)

skb_t  *skb_alloc(void);
/* skb whose data buffer holds up to cap bytes — backed by buf[] when cap fits,
 * else by a heap allocation (skb->ext). For reassembled datagrams > SKB_DATA_MAX. */
skb_t  *skb_alloc_big(uint32_t cap);
void    skb_free(skb_t *skb);

/* push/pull helpers */
static inline void *skb_push(skb_t *skb, uint16_t n)
{ skb->data -= n; skb->len += n; return skb->data; }
static inline void *skb_pull(skb_t *skb, uint16_t n)
{ skb->data += n; skb->len -= n; return skb->data; }

/* ── network device ──────────────────────────────────────── */

struct netdev;

/* An IPv6 address root gave a device over rtnetlink (`ip -6 addr add`), next
 * to the link-local and SLAAC ones the kernel forms itself. Linux keeps any
 * number, and so does a device here: the table grows as addresses come and
 * is freed when the last one goes (ipv6.c). */
typedef struct {
    in6_addr_t  addr;
    uint8_t     plen;          /* prefix length, 0..128 */
    uint32_t    flags;         /* IFA_F_* as given: NODAD, NOPREFIXROUTE, ... */
    uint64_t    valid_until;   /* kernel_ticks it lapses at, 0 = forever */
    uint64_t    pref_until;    /* kernel_ticks it turns deprecated at, 0 = never */
    uint64_t    cstamp;        /* kernel_ticks it was added at */
    uint8_t     noroute;       /* root deleted its prefix route (route6.c) */
} netaddr6_t;

/* net.ipv6.conf.NAME: the IPv6 settings of one device, and the namespace's
 * all and default sets, as Linux's addrconf sysctls. Only those Ranix acts on
 * (procfs.c says what each does and which values it takes). */
typedef struct {
    int accept_ra;      /* 0: Router Advertisements teach nothing (SLAAC, router), no RS */
    int disable_ipv6;   /* not 0: no IPv6 address, nothing sent or taken in */
    int hop_limit;      /* hop limit of the unicast packets sent, 1..255 */
    int use_tempaddr;   /* 0 or below: no temporary addresses, the only way here */
} ip6_cnf_t;
#define IP6_CNF_INIT { .accept_ra = 1, .disable_ipv6 = 0, .hop_limit = 64, .use_tempaddr = 0 }

#define IFNAMSIZ 16      /* an interface name with its NUL, as Linux */

typedef struct netdev {
    char        name[IFNAMSIZ];
    int         ifindex;    /* its number in its namespace, 1 for lo; never given again */
    uint8_t     renamed;    /* root gave it its name (sysfs name_assign_type) */
    uint8_t     mac[6];
    uint8_t     perm_mac[6];/* the address the hardware came with; zero: it has none */
    uint32_t    ip;     /* host byte order, e.g. 10<<24|0<<16|2<<8|15 */
    uint32_t    gw;
    uint32_t    mask;
    in6_addr_t  ip6_ll;     /* link-local address (fe80::, EUI-64 from MAC); :: when
                             * root deleted it or IPv6 is disabled on the device */
    in6_addr_t  ip6;        /* global/ULA address (SLAAC or static), :: if unset */
    in6_addr_t  ip6_router; /* default router (from a Router Advertisement) */
    int         ip6_has_router;
    uint64_t    ip6_valid_until;  /* kernel_ticks the SLAAC address lapses at, 0 = never */
    uint64_t    ip6_router_until; /* kernel_ticks the default router lapses at */
    /* root's own addresses (RTM_NEWADDR): ip6_conf_n of ip6_conf_cap entries in
     * the order added, found by ip6_conf_hash (2 * cap slots, each an index + 1
     * into ip6_conf, 0 empty). ipv6.c owns all four, under its lock. */
    netaddr6_t *ip6_conf;
    uint32_t    ip6_conf_n, ip6_conf_cap;
    uint32_t   *ip6_conf_hash;

    int       (*tx)(struct netdev *, skb_t *);
    void      (*tx_tell)(struct netdev *);  /* the card hears of the frames tx() put on its ring and
                                             * net_tx_hold() said to leave; NULL: tx() leaves none */
    /* tx() only queues the frame, and this has the driver take what is queued:
     * called with no lock held and interrupts on, once for all a send left.
     * NULL: tx() gives it to the device itself. */
    int       (*flush)(struct netdev *);
    volatile int tx_due;                  /* frames wait for flush() */
    struct netdev *flush_next;            /* the next one with a flush() */
    void      (*poll)(struct netdev *);   /* hardware poll, set by driver; called by net_poll alone, one CPU at a time */
    int       (*link_check)(struct netdev *); /* 1=carrier up, 0=down; NULL=always up */
    void      (*admin)(struct netdev *, int up); /* root set it up or down; NULL: nothing to do */
    /* One whole frame onto the wire now, polled, for netconsole: no allocation,
     * no sleep, no logging, callable with interrupts off. The driver's lock is
     * only tried (busy: -1, the frame dropped); force (a panic) skips it.
     * NULL: the driver cannot. */
    int       (*poll_xmit)(struct netdev *, const void *frame, uint32_t len, int force);
    int         link_up;                  /* current carrier state (link watcher) */
    int         admin_down;               /* root set it down (`ip link set X down`) */
    uint64_t    renew_tick;               /* when to renew the DHCP lease, 0 = none */
    int         static_ip;                /* root set the IPv4 address (SIOCSIFADDR):
                                           * no DHCP replaces it, as with no client */
    int         keep_dns;                 /* a gadget's link (USB): its lease does not
                                           * replace the system's DNS server */
    uint32_t    dns;                      /* the DNS server its last lease gave, 0 none
                                           * (/proc/net/pnp, host byte order) */
    void       *priv;
    struct nic *nic;          /* its driver is one that can move (drivers/net/nic.c) */
    struct wifi_if *wif;      /* an 802.11 interface's core state (kernel/net/wifi.c), NULL: wired */
    const char *driver;       /* its driver's name where that is not the PCI function's (a
                               * virtio card: "virtio_net" on a "virtio-pci" function) */
    int         sysfs_pci;    /* 1 + (bus << 8 | dev << 3 | fn) of its PCI function, 0 none:
                               * /sys/devices/.../ADDR/net/NAME, else /sys/devices/virtual/net */

    /* /proc/net/dev. Atomic: TX runs from syscalls, RX from any polling CPU. */
    volatile uint64_t rx_packets, rx_bytes, rx_dropped;
    volatile uint64_t tx_packets, tx_bytes, tx_dropped;

    /* RX queue — filled by poll, drained by net_poll */
    spinlock_t  rx_lock;
    volatile int rx_claimed;   /* somebody else empties the RX queue, not net_poll (netdev_rx_claim) */
    uint32_t    rx_looped;     /* how many of the queued frames were turned round here */
    skb_t      *rx_head;
    skb_t      *rx_tail;

    struct net_namespace *net_ns;     /* owning network namespace */
    struct netdev *ns_next;           /* the next one of its namespace (for_each_netdev) */
    uint16_t    mtu;                  /* SIOCSIFMTU; 0 = the default, 1500 */
    uint8_t     addr_gen_mode;        /* IPv6 IFLA_INET6_ADDR_GEN_MODE, as set over rtnetlink (0 eui64) */
    int         conf_tag;             /* net.ipv4.conf.NAME.tag: a label, as Linux's (no effect) */
    ip6_cnf_t   ip6_cnf;              /* net.ipv6.conf.NAME */
    uint8_t     ip6_ll_noroute;       /* root deleted the kernel's fe80::/64 (route6.c) */
    uint8_t     ip6_slaac_noroute;    /* root deleted the SLAAC prefix's route */
} netdev_t;

/* the device's IPv4 MTU: 1280..1500 (no device here carries more) */
static inline unsigned netdev_mtu(const netdev_t *d) { return d->mtu ? d->mtu : 1500; }

/* ── network namespace ───────────────────────────────────────
 * Each holds its own set of devices (a fresh ns has only its private
 * loopback); sockets and device lookups are scoped to a namespace so two
 * namespaces are isolated network stacks. */
/* One table per namespace, so names cannot cross and neither can a full table.
 * It starts at UNIX_REG_FIRST entries and doubles when full: Linux has no
 * limit, and 64 was too few for Arch's systemd 262 with its services
 * (systemctl's bus socket got ENOSPC on bind). */
#define UNIX_REG_FIRST 64
/* a bound name: the abstract name's bytes or the path as bound, and for a
 * path the socket file itself (filesystem, inode), which is what Linux looks a
 * pathname socket up by: any path to that file reaches it (/var/run -> /run) */
typedef struct { char path[108]; int pathlen; struct socket *sock; uint32_t sdev; uint64_t ino; } unix_bind_t;

typedef struct net_namespace {
    int           refcount;
    unsigned long inum;
    int           last_ifindex;       /* the highest number given out */
    netdev_t     *devs;               /* its devices, in the order they came (for_each_netdev) */
    netdev_t      lo;                 /* this namespace's private loopback */
    unix_bind_t  *unix_reg;           /* unix_reg_cap entries, under syscall_net.c's unix_reg_lock */
    int           unix_reg_cap;
    struct net_namespace *dying_next; /* net_ns_put to net_poll */
    struct user_namespace *owner;     /* its creator's user ns: whose CAP_NET_ADMIN counts (NULL: init) */
    int           ip_forward;         /* net.ipv4.ip_forward: route packets not for this machine */
    int           conf_all_tag;       /* net.ipv4.conf.all.tag */
    int           conf_default_tag;   /* net.ipv4.conf.default.tag: a new device's */
    ip6_cnf_t     ip6_cnf_all;        /* net.ipv6.conf.all */
    ip6_cnf_t     ip6_cnf_default;    /* net.ipv6.conf.default: a new device's */
    struct route6 *rt6;               /* root's IPv6 routes: rt6_n of rt6_cap (route6.c) */
    uint32_t      rt6_n, rt6_cap;
} net_namespace_t;

/* The devices of a namespace the caller holds. One joins at the end and stays as
 * long as its namespace, so the walk takes no lock. */
#define for_each_netdev(d, ns) \
    for (netdev_t *d = __atomic_load_n(&(ns)->devs, __ATOMIC_ACQUIRE); d; \
         d = __atomic_load_n(&d->ns_next, __ATOMIC_ACQUIRE))

extern net_namespace_t init_net_ns;
extern unix_bind_t init_unix_reg[UNIX_REG_FIRST];
net_namespace_t *current_net_ns(void);
/* The caller holds cap over network namespace ns (Linux ns_capable(net->user_ns)):
 * the machine's, or for one made inside a user namespace, its own set there. */
int net_capable(net_namespace_t *ns, int cap);
net_namespace_t *net_ns_get(net_namespace_t *ns);
void             net_ns_put(net_namespace_t *ns);
net_namespace_t *net_ns_create(struct user_namespace *owner);   /* new, with its own loopback; owner's root runs it */

struct vfs_file;
net_namespace_t *nsfile_to_net(struct vfs_file *f);

void net_register(netdev_t *dev);
void netdev_alloc_name(netdev_t *dev, const char *prefix);   /* before net_register */
int  net_rename(netdev_t *dev, const char *want);            /* root's name for it: 0, -EINVAL, -EEXIST */
netdev_t *net_dev(int idx);          /* idx-th device in the current namespace */
netdev_t *net_dev_in(net_namespace_t *ns, int idx);
netdev_t *net_dev_by_ip_in(net_namespace_t *ns, uint32_t ip);
int       net_ifindex(const netdev_t *dev);   /* 0: not registered */
netdev_t *net_dev_by_index(net_namespace_t *ns, int ifindex);
int       net_set_admin_up(netdev_t *dev, int up);   /* root's link up/down */
netdev_t *net_default_dev(net_namespace_t *ns);     /* real NIC if present, else loopback */
/* Egress device for a destination in ns, which for a socket is the one it was made
 * in, wherever its user is now; oif != NULL (SO_BINDTODEVICE) restricts the choice
 * to that device. No route: the namespace's loopback = unreachable. */
netdev_t *net_route_dev(net_namespace_t *ns, uint32_t dst_ip, netdev_t *oif);
netdev_t *net_route_dev6(net_namespace_t *ns, const in6_addr_t *dst, netdev_t *oif);
/* Loopback as Linux models it: a device of its own type, not an address. A new
 * namespace's is down and has no address; setting it up gives it 127.0.0.1/8
 * and ::1 when it has none; setting it down drops ::1 and keeps 127.0.0.1.
 * net_local4 is the local table: a device's own IPv4 address, and loopback's
 * whole prefix (127.0.0.1/8 makes 127/8 local), up or down as on Linux.
 * net_unreachable4: d came back from net_route_dev for dst, and is the
 * loopback only because nothing routes there. */
int       netdev_is_loopback(const netdev_t *d);
netdev_t *net_local4(net_namespace_t *ns, uint32_t ip);
int       net_unreachable4(const netdev_t *d, uint32_t dst);
int       net_lo6_reachable(net_namespace_t *ns);   /* ::1 is local now */

/* A device can carry traffic: root has not set it down and it has a carrier
 * (a device without a carrier watcher always has one). */
static inline int netdev_usable(const netdev_t *d)
{
    return !d->admin_down && (d->link_up || !d->link_check);
}

/* Set once the boot's devices are registered and configured (net_dhcp_all). A
 * hotplugged device found earlier waits for it, so the built-in NICs keep their
 * interface numbers (and route metrics) whatever is plugged in at boot. */
extern volatile int net_boot_done;

/* Called from scheduler tick / idle loop — drains RX queues */
void net_poll(void);
int  net_tx_hold(void);   /* for tx(): 1, the frame may wait for tx_tell(), which comes; 0, tell the card now */

/* Wake the RX softirq thread — called from a driver's RX interrupt handler */
void net_rx_wake(void);
void net_lo_drain(void);   /* after a send: receive its own loopback frames here */

/* Push received skb onto dev's RX queue */
void netdev_rx_enqueue(netdev_t *dev, skb_t *skb);
void netdev_loop(netdev_t *dev, skb_t *skb);       /* a frame to our own address: taps, then rx */
/* Forget what Router Advertisements taught the device (SLAAC address, default
 * router): the link went down and up, possibly onto another network, or root
 * took the device down (Linux flushes them then too). */
void ipv6_autoconf_forget(netdev_t *dev, const char *why);
void ipv6_autoconf_expire(netdev_t *dev);          /* drop what outlived its lifetime */
/* net.ipv6.conf.NAME.disable_ipv6 set to disable: when IPv6 goes off, every
 * IPv6 address of the device goes with it; when it comes back on, so does its
 * link-local (unless its address generation mode is none) and the routers on
 * the link are asked again */
void ipv6_dev_set_disabled(netdev_t *dev, int disable);
void netdev_rx_drop(netdev_t *dev);              /* driver discarded a frame */
void netdev_count_tx(netdev_t *dev, uint32_t len);
/* Every frame leaves through here, not dev->tx: this is what counts it. */
int  netdev_tx(netdev_t *dev, skb_t *skb);
/* From now on dev's tx() only queues. For a card, which never goes. */
void netdev_set_flush(netdev_t *dev, int (*flush)(netdev_t *));
/* Frames this task sent and a driver only queued go to their device now. Where
 * a sender has let go of its locks, before it waits for an answer; the end of a
 * system call does it too. */
void net_tx_flush(void);
#define NET_TX_BATCH 32   /* a long send stops for it this often: 45 KB for one crossing and one doorbell */
/* Run fn(arg) in the net thread, while no poll is on, and wait for it: its answer */
int  net_thread_run(int (*fn)(void *), void *arg);
skb_t *netdev_rx_dequeue(netdev_t *dev);
void netdev_rx_claim(netdev_t *dev, int on);     /* on: the caller empties dev's RX queue, not net_poll */

void net_init(void);
void net_dhcp_all(void);
extern int net_drop_n;                           /* test hook: drop every n-th loopback frame */
/* dhcp.c */
int  dhcp_configure(netdev_t *dev, uint32_t *out_dns, int can_sleep);
extern uint32_t dhcp_last_lease;

#endif
