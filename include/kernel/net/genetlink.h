/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef _KERNEL_NET_GENETLINK_H
#define _KERNEL_NET_GENETLINK_H

/* Generic netlink (NETLINK_GENERIC): families that register a name, commands
 * and multicast groups, found by userspace through the controller "nlctrl"
 * (kernel/net/genetlink.c). A family answers a request by building messages
 * with genl_msg_* and handing them to genl_reply; events go out with
 * genl_multicast or genl_unicast. */

#include <uapi/types.h>

struct socket;
struct net_namespace;

#define NLM_F_REQUEST_ 0x001
#define NLM_F_MULTI_   0x002
#define NLM_F_ACK_     0x004
#define NLM_F_DUMP_    0x300

typedef struct { uint32_t len; uint16_t type, flags; uint32_t seq, pid; } genl_nlhdr_t;

/* A message being built: one netlink message (header, genl header,
 * attributes) in a heap buffer that grows as attributes are added. */
#define GENL_NEST_MAX 8
typedef struct {
    uint8_t *buf;
    uint32_t len, cap;
    uint32_t nest[GENL_NEST_MAX];
    int      depth;
    int      err;          /* -ENOMEM once a put failed: the message is not sent */
} genl_msg_t;

/* One request, as a family's handler sees it */
typedef struct genl_req {
    struct socket *s;            /* the asking socket (its namespace, its port) */
    const genl_nlhdr_t *h;
    uint8_t  cmd, version;
    const uint8_t *attrs;        /* the attributes after the genl header */
    uint32_t alen;
    int      dump;               /* NLM_F_DUMP: answer every object, end with DONE */
} genl_req_t;

typedef struct { uint8_t cmd; uint8_t flags; } genl_op_t;   /* flags: GENL_ADMIN_PERM (CAP_NET_ADMIN of the machine), GENL_UNS_ADMIN_PERM (over the socket's network namespace), CAP_DO/DUMP */

typedef struct genl_family {
    const char *name;
    uint16_t id;                 /* set by genl_register */
    uint8_t  version;
    uint32_t maxattr;
    const genl_op_t *ops;
    int      nops;
    const char *const *mcgrps;   /* multicast group names, in the family's order */
    int      nmcgrps;
    uint32_t mcgrp_first;        /* id of mcgrps[0], set by genl_register */
    void   (*gone)(const struct net_namespace *ns, uint32_t port);   /* a socket closed; NULL: of no interest */
    int    (*handle)(genl_req_t *r);   /* 0 or -errno; a dump's DONE is added after 0 */
} genl_family_t;

int  genl_register(genl_family_t *f);
/* the request handler, from netlink.c for every NETLINK_GENERIC message */
void genl_port_gone(const struct socket *s);   /* a generic netlink socket closes: the families forget its port */
void genl_request(struct socket *s, const genl_nlhdr_t *h, const uint8_t *body, uint32_t blen);

/* building */
int  genl_msg_init(genl_msg_t *m, uint32_t cap);
void genl_msg_free(genl_msg_t *m);
void genl_msg_begin(genl_msg_t *m, uint16_t type, uint16_t flags, uint32_t seq, uint32_t pid,
                    uint8_t cmd, uint8_t version);
void genl_msg_end(genl_msg_t *m);
void genl_put(genl_msg_t *m, uint16_t type, const void *data, uint32_t n);
void genl_put_u8(genl_msg_t *m, uint16_t type, uint8_t v);
void genl_put_u16(genl_msg_t *m, uint16_t type, uint16_t v);
void genl_put_u32(genl_msg_t *m, uint16_t type, uint32_t v);
void genl_put_u64(genl_msg_t *m, uint16_t type, uint64_t v);
void genl_put_flag(genl_msg_t *m, uint16_t type);
void genl_put_str(genl_msg_t *m, uint16_t type, const char *s);
void genl_nest(genl_msg_t *m, uint16_t type);
void genl_nest_end(genl_msg_t *m);

/* a reply to r's socket: the message begun with the request's seq and the
 * socket's port, and flags MULTI on a dump */
void genl_reply_begin(genl_msg_t *m, const genl_req_t *r, const genl_family_t *f, uint8_t cmd);
int  genl_reply(const genl_req_t *r, genl_msg_t *m);
/* an event to group g (index into f->mcgrps) of the namespace ns (NULL: all) */
void genl_event_begin(genl_msg_t *m, const genl_family_t *f, uint8_t cmd);
void genl_multicast(const genl_family_t *f, int g, struct net_namespace *ns, genl_msg_t *m);
/* an event to one port of the namespace (a socket that owns the operation) */
int  genl_unicast(struct net_namespace *ns, uint32_t portid, genl_msg_t *m);

/* attributes of a request */
const void *genl_attr(const uint8_t *attrs, uint32_t alen, uint16_t type, uint16_t *len);
int genl_attr_u32(const uint8_t *attrs, uint32_t alen, uint16_t type, uint32_t *v);
int genl_attr_u64(const uint8_t *attrs, uint32_t alen, uint16_t type, uint64_t *v);
/* the i-th attribute of a list (nested or flat): its type, data and length; -1 past the end */
int genl_attr_next(const uint8_t *attrs, uint32_t alen, uint32_t *off, uint16_t *type,
                   const uint8_t **data, uint16_t *len);

/* netlink.c: one datagram from the kernel onto s, bounded by nothing but the
 * reply backlog (an answer the socket asked for); a datagram to the socket of
 * port portid in ns of protocol proto */
int netlink_reply(struct socket *s, const void *data, uint32_t n);
int netlink_unicast_port(int proto, struct net_namespace *ns, uint32_t portid,
                         const void *data, uint32_t n);
void netlink_ns_multicast(int proto, struct net_namespace *ns, uint32_t group,
                          const void *data, uint32_t n);

#endif
