/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef _KERNEL_NET_NETLINK_H
#define _KERNEL_NET_NETLINK_H

#include <uapi/netlink.h>
#include <kernel/net/net.h>
#include <kernel/lib/string.h>
#include <kernel/errno.h>

struct socket;

/*
 * The netlink core (kernel/net/netlink.c, nlmsg.c): messages in and out,
 * dumps, groups. The protocols on it: rtnetlink (kernel/net/rtnetlink.h),
 * nfnetlink, generic netlink, uevents.
 */

/* ── building ─────────────────────────────────────────────────────────────
 * A buffer that grows as messages are added, one datagram in the end. A put
 * that finds no room sets err and every later put does nothing, so a message
 * is built straight through and checked once: nlmsg_end() returns the error
 * and takes an unfinished message back out. */
#define NL_NEST_MAX 12
typedef struct nlbuf {
	uint8_t *buf;
	uint32_t len, cap;
	uint32_t max;                /* never grows past this: a dump's datagram size */
	uint32_t msg;                /* where the message being built begins */
	uint32_t nest[NL_NEST_MAX];
	int      depth;
	int      err;                /* -ENOMEM or -EMSGSIZE */
} nlbuf_t;

#define NLB_MAX   (60u * 1024)   /* an ordinary datagram's limit */

int   nlb_init(nlbuf_t *b, uint32_t cap, uint32_t max);
void  nlb_free(nlbuf_t *b);

/* A message: its header, then hlen bytes of the protocol's own header (zeroed
 * when hdr is NULL). Returns that header's place, NULL without room; it stays
 * valid only until the next put. */
void *nlmsg_begin(nlbuf_t *b, uint16_t type, uint16_t flags, uint32_t seq, uint32_t portid,
                  const void *hdr, uint32_t hlen);
int   nlmsg_end(nlbuf_t *b);         /* 0, or the error with the message taken back out */
void  nlmsg_cancel(nlbuf_t *b);      /* take the message being built back out */
nlmsghdr_t *nlmsg_hdr(nlbuf_t *b);   /* of the message being built */

void nl_raw(nlbuf_t *b, const void *data, uint32_t n);   /* bytes, padded to 4 */
void nla_put(nlbuf_t *b, uint16_t type, const void *data, uint32_t n);
void nla_put_u8(nlbuf_t *b, uint16_t type, uint8_t v);
void nla_put_u16(nlbuf_t *b, uint16_t type, uint16_t v);
void nla_put_u32(nlbuf_t *b, uint16_t type, uint32_t v);
void nla_put_u64(nlbuf_t *b, uint16_t type, uint64_t v);
void nla_put_be16(nlbuf_t *b, uint16_t type, uint16_t v);   /* v in host order, big-endian on the wire */
void nla_put_be32(nlbuf_t *b, uint16_t type, uint32_t v);
void nla_put_be64(nlbuf_t *b, uint16_t type, uint64_t v);
void nla_put_str(nlbuf_t *b, uint16_t type, const char *s);  /* with its NUL */
void nla_put_flag(nlbuf_t *b, uint16_t type);
void *nla_reserve(nlbuf_t *b, uint16_t type, uint32_t n);    /* zeroed; valid until the next put */
void nla_nest(nlbuf_t *b, uint16_t type);        /* sets NLA_F_NESTED */
void nla_nest_plain(nlbuf_t *b, uint16_t type);  /* for old tables that never set it */
void nla_nest_end(nlbuf_t *b);
void nla_nest_cancel(nlbuf_t *b);

/* ── reading ──────────────────────────────────────────────────────────────── */

/* Why a request failed, for a socket with NETLINK_EXT_ACK: a constant string,
 * and the attribute (inside the request) that was wrong */
typedef struct nl_ext {
	const char *msg;
	const void *bad;
	uint16_t    miss_type;       /* an attribute that should have been there */
} nl_ext_t;

static inline const void *nla_data(const nlattr_t *a) { return a + 1; }
static inline uint32_t nla_len(const nlattr_t *a)  { return a->nla_len - NLA_HDRLEN; }
static inline uint16_t nla_type(const nlattr_t *a) { return a->nla_type & NLA_TYPE_MASK; }

static inline uint8_t  nla_u8(const nlattr_t *a)  { return *(const uint8_t *)nla_data(a); }
static inline uint16_t nla_u16(const nlattr_t *a) { uint16_t v; memcpy(&v, nla_data(a), 2); return v; }
static inline uint32_t nla_u32(const nlattr_t *a) { uint32_t v; memcpy(&v, nla_data(a), 4); return v; }
static inline uint64_t nla_u64(const nlattr_t *a) { uint64_t v; memcpy(&v, nla_data(a), 8); return v; }
static inline uint16_t nla_be16(const nlattr_t *a) { return ntohs(nla_u16(a)); }
static inline uint32_t nla_be32(const nlattr_t *a) { return ntohl(nla_u32(a)); }
uint64_t nla_be64(const nlattr_t *a);
static inline const char *nla_str(const nlattr_t *a) { return nla_data(a); }   /* checked by the policy */

/* What an attribute must look like. A type with no entry (NLA_ANY) is taken as
 * it is. */
enum {
	NLA_ANY,
	NLA_U8, NLA_U16, NLA_U32, NLA_U64,   /* at least that long */
	NLA_STR,       /* NUL-ended within the attribute; len: longest without the NUL, 0 any */
	NLA_BIN,       /* at most len bytes */
	NLA_EXACT,     /* exactly len bytes */
	NLA_MIN,       /* at least len bytes */
	NLA_NEST,      /* a list of attributes */
	NLA_FLAG,      /* no data */
	NLA_REJECT,    /* not taken in a request */
};
typedef struct { uint8_t type; uint16_t len; } nla_policy_t;

/* The attributes of a list by type: tb[0..max], the last one of a type wins,
 * types above max are passed over. pol has max + 1 entries or is NULL. */
int nla_parse(const nlattr_t **tb, int max, const void *head, uint32_t len,
              const nla_policy_t *pol, nl_ext_t *ext);
static inline int nla_parse_nested(const nlattr_t **tb, int max, const nlattr_t *a,
                                   const nla_policy_t *pol, nl_ext_t *ext)
{
	return nla_parse(tb, max, nla_data(a), nla_len(a), pol, ext);
}
/* the attribute at p with rem bytes left, or NULL at the end or a broken one */
const nlattr_t *nla_ok(const void *p, uint32_t rem);
#define nla_for_each(a, head, len) \
	for (uint32_t a##_o = 0; ((a) = nla_ok((const uint8_t *)(head) + a##_o, a##_o < (len) ? (len) - a##_o : 0)) != NULL; \
	     a##_o += NLMSG_ALIGN((a)->nla_len))
#define nla_for_each_nested(a, nest) nla_for_each(a, nla_data(nest), nla_len(nest))

/* ── requests ─────────────────────────────────────────────────────────────── */

typedef struct nl_req {
	struct socket    *s;         /* who asks */
	net_namespace_t  *ns;        /* the socket's, whoever holds it now */
	const nlmsghdr_t *h;
	const uint8_t    *body;      /* after the netlink header */
	uint32_t          blen;
	uint32_t          portid;    /* the asker's port */
	nl_ext_t          ext;
} nl_req_t;

/* fail with a reason a program with NETLINK_EXT_ACK can show */
static inline int nl_fail(nl_req_t *r, int err, const char *msg) { r->ext.msg = msg; return err; }
static inline int nl_fail_at(nl_req_t *r, int err, const nlattr_t *a, const char *msg)
{
	r->ext.msg = msg;
	r->ext.bad = a;
	return err;
}

/* The answer to r: b becomes one datagram on the asker's queue and is freed.
 * 0 or -errno (b's own error included). */
int nl_reply(const nl_req_t *r, nlbuf_t *b);
int netlink_reply(struct socket *s, const void *data, uint32_t n);   /* the same from raw bytes */

/* ── dumps ────────────────────────────────────────────────────────────────
 * A dump is made piece by piece as the asker reads, so its size has no limit
 * and no lock is held between pieces. next() adds messages with NLM_F_MULTI
 * until one does not fit (nlmsg_end() fails): it returns 1 and continues with
 * that message on the next call, from what it kept in args. At the end it
 * returns 0, and the core adds NLMSG_DONE; -errno ends it there with that
 * error. A table that changed between two pieces is told with nl_dump_gen(). */
typedef struct nl_dump {
	int   (*next)(struct nl_dump *d, nlbuf_t *b);
	void  (*done)(struct nl_dump *d);    /* or NULL; data is freed after it */
	net_namespace_t *ns;
	nl_req_t *req;                       /* the request, for its filters: during the first call only */
	uint32_t portid, seq;
	uint16_t type;                       /* the request's */
	uint8_t  family;                     /* its first byte */
	uint8_t  strict;                     /* NETLINK_GET_STRICT_CHK: filters are meant */
	uint16_t answer_flags;               /* NLM_F_DUMP_FILTERED once a filter was used */
	uint32_t gen;                        /* the table's generation at the first piece, 0 none */
	uint8_t  intr;
	uint64_t args[8];
	void    *data;                       /* kmalloc'd by whoever started it, or NULL */
} nl_dump_t;

/* From a request handler: 0, or -EBUSY when the socket has a dump running,
 * -ENOMEM. data is freed in either case. The handler returns NL_DUMPING. */
int nl_dump_start(nl_req_t *r, int (*next)(nl_dump_t *, nlbuf_t *), void (*done)(nl_dump_t *), void *data);
#define NL_DUMPING 1
/* a message of a dump */
void *nl_dump_msg(nl_dump_t *d, nlbuf_t *b, uint16_t type, const void *hdr, uint32_t hlen);
void nl_dump_gen(nl_dump_t *d, uint32_t gen);

/* ── groups ───────────────────────────────────────────────────────────────── */

#define NL_GROUP_MAX 128

/* b's messages to every socket of ns (NULL: of every namespace) that joined the
 * group; b stays the caller's. Callable with interrupts off. */
void nl_multicast_buf(net_namespace_t *ns, int proto, uint32_t group, const nlbuf_t *b);
/* the same, skipping the port that caused it (0: none) */
void nl_multicast_but(net_namespace_t *ns, int proto, uint32_t group, const nlbuf_t *b, uint32_t portid);
/* is there anybody? Saves building the message. */
int  nl_listening(net_namespace_t *ns, int proto, uint32_t group);
/* b to the socket of that port; -ECONNREFUSED when there is none */
int  nl_unicast(net_namespace_t *ns, int proto, uint32_t portid, const nlbuf_t *b);

/* A protocol's requests. handle() answers one message: 0 (an ACK follows if
 * asked for), -errno, or NL_DUMPING. For whole datagrams (nfnetlink's batches)
 * a protocol sets datagram() instead. */
typedef struct nl_proto {
	int  proto;
	int  (*handle)(nl_req_t *r);
	void (*datagram)(struct socket *s, const void *buf, uint32_t len);
	/* may s join the group? 0 or -errno; NULL: anybody */
	int  (*join)(struct socket *s, uint32_t group);
	void (*gone)(net_namespace_t *ns, uint32_t portid);   /* a socket of this protocol closed */
} nl_proto_t;
void nl_proto_register(const nl_proto_t *p);
/* for datagram(): each message in turn through handle, with its ACK or error */
void nl_each_message(struct socket *s, const void *buf, uint32_t len, int (*handle)(nl_req_t *));
void nl_ack(const nl_req_t *r, int err);   /* an NLMSG_ERROR of its own */

#endif
