/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef _KERNEL_NET_IPV6_H
#define _KERNEL_NET_IPV6_H

#include <kernel/net/net.h>   /* in6_addr_t lives here so netdev_t can embed it */

/* next-header values reuse the IPv4 protocol numbers, plus ICMPv6 */
#define IP6_NH_HOPOPTS  0    /* hop-by-hop options (extension header) */
#define IP6_NH_TCP      6
#define IP6_NH_UDP      17
#define IP6_NH_ROUTING  43   /* routing (extension header) */
#define IP6_NH_FRAGMENT 44   /* fragment (extension header) */
#define IP6_NH_ICMPV6   58
#define IP6_NH_NONE     59   /* no next header */
#define IP6_NH_DSTOPTS  60   /* destination options (extension header) */

typedef struct {
    uint8_t    ver_tc_fl[4]; /* version(4) | traffic-class(8) | flow-label(20) */
    uint16_t   payload_len;  /* big-endian: bytes after this 40-byte header */
    uint8_t    next_hdr;     /* upper-layer protocol (no extension headers yet) */
    uint8_t    hop_limit;
    in6_addr_t src;
    in6_addr_t dst;
} __attribute__((packed)) ipv6_hdr_t;

/* Fragment extension header (RFC 8200 §4.5) */
typedef struct {
    uint8_t  next_hdr;
    uint8_t  reserved;
    uint16_t frag_off;   /* big-endian: offset(13) | res(2) | M(1) */
    uint32_t id;
} __attribute__((packed)) ipv6_frag_hdr_t;
#define IP6_FRAG_MF      0x0001
#define IP6_FRAG_OFFMASK 0xfff8

extern const in6_addr_t in6addr_loopback;   /* ::1 */
extern const in6_addr_t in6addr_any;        /* :: */

static inline int in6_eq(const in6_addr_t *a, const in6_addr_t *b)
{ for (int i = 0; i < 16; i++) if (a->s6[i] != b->s6[i]) return 0; return 1; }

static inline int in6_is_mcast(const in6_addr_t *a) { return a->s6[0] == 0xff; }
static inline int in6_is_unspec(const in6_addr_t *a)   /* :: */
{ for (int i = 0; i < 16; i++) if (a->s6[i]) return 0; return 1; }
/* ::ffff:a.b.c.d, the address an IPv6 socket knows an IPv4 one by (RFC 4291
 * 2.5.5.2); v4 in host order */
static inline void in6_set_v4mapped(in6_addr_t *a, uint32_t v4)
{
    for (int i = 0; i < 10; i++) a->s6[i] = 0;
    a->s6[10] = a->s6[11] = 0xff;
    a->s6[12] = (uint8_t)(v4 >> 24); a->s6[13] = (uint8_t)(v4 >> 16);
    a->s6[14] = (uint8_t)(v4 >> 8);  a->s6[15] = (uint8_t)v4;
}

static inline int in6_is_ll(const in6_addr_t *a)     /* fe80::/10 */
{ return a->s6[0] == 0xfe && (a->s6[1] & 0xc0) == 0x80; }

void ipv6_rx(netdev_t *dev, skb_t *skb);
/* Prepend the IPv6 header and send. skb->data/len = payload on entry. */
int  ipv6_tx(netdev_t *dev, skb_t *skb, const in6_addr_t *dst, uint8_t next_hdr);
/* as ipv6_tx, for a socket: hops its hop limit (-1: the kernel's choice), and
 * mcloop for a multicast that comes back here too when dev is in the group */
int  ipv6_tx_opt(netdev_t *dev, skb_t *skb, const in6_addr_t *dst, uint8_t next_hdr, int hops, int mcloop);
/* the same from the address *src, a checksum made over it */
int  ipv6_tx_from(netdev_t *dev, skb_t *skb, const in6_addr_t *src, const in6_addr_t *dst,
                  uint8_t next_hdr, int hops, int mcloop);

/* one's-complement sum over the IPv6 pseudo-header + upper-layer segment */
uint16_t ipv6_pseudo_cksum(const in6_addr_t *src, const in6_addr_t *dst,
                           uint8_t next_hdr, const void *seg, uint16_t seg_len);
/* the upper-layer checksum of a received segment (ICMPv6, UDP, TCP), all
 * three mandatory over IPv6 (a UDP 0 is refused, as Linux's udp6 without
 * zero-checksum tunnels): 1 when it adds up */
int ipv6_l4_csum_ok(const ipv6_hdr_t *ip6, uint8_t nh, const uint8_t *seg, uint32_t len);

/* derive the EUI-64 link-local address (fe80::...) from a MAC */
void ipv6_linklocal_from_mac(const uint8_t mac[6], in6_addr_t *out);

/* pick the source address this device would use to reach dst */
in6_addr_t ipv6_src_for(netdev_t *dev, const in6_addr_t *dst);
/* the same for a socket that has the address *own: that one, while it is ours and can be a source */
in6_addr_t ipv6_src_of(netdev_t *dev, const in6_addr_t *own, const in6_addr_t *dst);

/* reachability gate for connect()/sendto() fast-fail (EHOSTUNREACH) */
int        ipv6_reachable(netdev_t *dev, const in6_addr_t *dst);

/* Is a one of dev's own addresses (loopback's ::1, the link-local, SLAAC's,
 * or one root added)? */
int        ipv6_addr_owned(netdev_t *dev, const in6_addr_t *a);
/* the device of ns that holds a, or NULL */
netdev_t  *ipv6_addr_dev(net_namespace_t *ns, const in6_addr_t *a);

/* RTM_NEWADDR / RTM_DELADDR for AF_INET6. Lifetimes are in seconds, all ones
 * for forever; replace is NLM_F_REPLACE without NLM_F_EXCL. */
#define IN6_IFA_F_NODAD          0x02
#define IN6_IFA_F_OPTIMISTIC     0x04
#define IN6_IFA_F_HOMEADDRESS    0x10
#define IN6_IFA_F_DEPRECATED     0x20
#define IN6_IFA_F_PERMANENT      0x80
#define IN6_IFA_F_MANAGETEMPADDR 0x100
#define IN6_IFA_F_NOPREFIXROUTE  0x200
#define IN6_IFA_F_MCAUTOJOIN     0x400
/* a copy of root's address number i on dev (0 up, in the order added):
 * 0, or -1 past the last one */
int        ipv6_conf_get(netdev_t *dev, uint32_t i, netaddr6_t *out);
/* drop all of them and their table (a device going away) */
void       ipv6_conf_free(netdev_t *dev);
int        ipv6_addr_add(netdev_t *dev, const in6_addr_t *a, uint8_t plen, uint32_t flags,
                         uint32_t valid, uint32_t pref, int replace);
int        ipv6_addr_del(netdev_t *dev, const in6_addr_t *a, uint8_t plen);
/* drop root's addresses whose valid lifetime has ended */
void       ipv6_addr_expire(netdev_t *dev);
/* root deleted the route of prefix net/plen: root's addresses in it keep no
 * route (until they are added again) */
void       ipv6_conf_unroute(netdev_t *dev, const in6_addr_t *net, uint8_t plen);

/* ── routes (route6.c) ── */
#define RT6_PROTO_KERNEL   2      /* rtnetlink's RTPROT_KERNEL */
#define RT6_PROTO_RA       9      /* RTPROT_RA: learned from a Router Advertisement */
#define RT6_METRIC_KERNEL  256    /* Linux's IP6_RT_PRIO_ADDRCONF */
#define RT6_METRIC_RA      1024   /* Linux's default router metric */
#define RT6_METRIC_USER    1024   /* IP6_RT_PRIO_USER: root's when it gives none */
/* what made a route: the kernel, from one thing a device has, or root */
#define RT6_ROOT      0
#define RT6_K_LO      1   /* lo's ::1/128 */
#define RT6_K_CONF    2   /* the prefix of an address root added */
#define RT6_K_SLAAC   3   /* the /64 of the SLAAC address */
#define RT6_K_LL      4   /* fe80::/64 */
#define RT6_K_DEFAULT 5   /* default via the router that advertised itself */
typedef struct route6 {
    in6_addr_t dst;       /* masked to plen */
    in6_addr_t gw;        /* next hop when has_gw, else the destination is on the link */
    netdev_t  *dev;
    uint32_t   metric;    /* lower wins between routes of one prefix */
    uint8_t    plen;
    uint8_t    has_gw;
    uint8_t    proto;     /* RTPROT_*, as given */
    uint8_t    kind;      /* RT6_ROOT or RT6_K_* */
} route6_t;
/* every route of ns, the kernel's then root's; fn returning non-zero stops it */
int        route6_walk(net_namespace_t *ns, int (*fn)(const route6_t *, void *), void *arg);
/* the device for dst (only oif's routes when oif is given) and in *nexthop
 * the neighbour to hand it to; NULL when no route matches */
netdev_t  *route6_lookup(net_namespace_t *ns, const in6_addr_t *dst, netdev_t *oif, in6_addr_t *nexthop);
/* root's route: RT_ADD, RT_REPLACE or RT_CHANGE (route.h); the same route is
 * the same prefix, metric and device */
int        route6_add(net_namespace_t *ns, const route6_t *r, int mode);
/* the first route matching r's prefix and its non-zero fields, in *gone
 * when it is given; -ESRCH none */
int        route6_del(net_namespace_t *ns, const route6_t *r, route6_t *gone);
void       route6_flush_dev(netdev_t *dev);   /* root's routes through dev go */
void       route6_forget(net_namespace_t *ns, netdev_t *dev);   /* the same in ns, which dev has left */
void       route6_free(net_namespace_t *ns);  /* the namespace goes */

/* ::ffff:a.b.c.d → a.b.c.d (host order) */
static inline int in6_v4mapped(const in6_addr_t *a, uint32_t *v4)
{
    const uint8_t *b = a->s6;
    for (int i = 0; i < 10; i++) if (b[i]) return 0;
    if (b[10] != 0xff || b[11] != 0xff) return 0;
    *v4 = ((uint32_t)b[12] << 24) | ((uint32_t)b[13] << 16) | ((uint32_t)b[14] << 8) | b[15];
    return 1;
}

/* A packet for dst that leaves through dev turns round in this machine */
int ipv6_to_self(netdev_t *dev, const in6_addr_t *dst);

#endif
