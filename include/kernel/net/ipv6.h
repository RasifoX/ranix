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
static inline int in6_is_ll(const in6_addr_t *a)     /* fe80::/10 */
{ return a->s6[0] == 0xfe && (a->s6[1] & 0xc0) == 0x80; }

void ipv6_rx(netdev_t *dev, skb_t *skb);
/* Prepend the IPv6 header and send. skb->data/len = payload on entry. */
int  ipv6_tx(netdev_t *dev, skb_t *skb, const in6_addr_t *dst, uint8_t next_hdr);

/* one's-complement sum over the IPv6 pseudo-header + upper-layer segment */
uint16_t ipv6_pseudo_cksum(const in6_addr_t *src, const in6_addr_t *dst,
                           uint8_t next_hdr, const void *seg, uint16_t seg_len);

/* derive the EUI-64 link-local address (fe80::...) from a MAC */
void ipv6_linklocal_from_mac(const uint8_t mac[6], in6_addr_t *out);

/* pick the source address this device would use to reach dst */
in6_addr_t ipv6_src_for(netdev_t *dev, const in6_addr_t *dst);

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

#endif
