/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef UAPI_NETLINK_H
#define UAPI_NETLINK_H

#include <uapi/types.h>

/* The netlink wire format (RFC 3549, netlink(7)): numbers and layouts of the
 * user ABI. */

typedef struct {
	uint32_t nlmsg_len;      /* the whole message, this header included */
	uint16_t nlmsg_type;
	uint16_t nlmsg_flags;
	uint32_t nlmsg_seq;
	uint32_t nlmsg_pid;
} nlmsghdr_t;

typedef struct {
	uint16_t nla_len;        /* header and data, without the padding */
	uint16_t nla_type;
} nlattr_t;

#define NLA_F_NESTED        0x8000
#define NLA_F_NET_BYTEORDER 0x4000
#define NLA_TYPE_MASK       0x3fff

#define NLMSG_ALIGN(n) (((n) + 3u) & ~3u)
#define NLA_HDRLEN     4u

/* nlmsg_type below 16 is netlink's own */
enum { NLMSG_NOOP = 1, NLMSG_ERROR = 2, NLMSG_DONE = 3, NLMSG_OVERRUN = 4, NLMSG_MIN_TYPE = 16 };

/* nlmsg_flags */
#define NLM_F_REQUEST       0x001
#define NLM_F_MULTI         0x002
#define NLM_F_ACK           0x004
#define NLM_F_ECHO          0x008
#define NLM_F_DUMP_INTR     0x010
#define NLM_F_DUMP_FILTERED 0x020
/* on a GET */
#define NLM_F_ROOT          0x100
#define NLM_F_MATCH         0x200
#define NLM_F_DUMP          (NLM_F_ROOT | NLM_F_MATCH)
/* on a NEW */
#define NLM_F_REPLACE       0x100
#define NLM_F_EXCL          0x200
#define NLM_F_CREATE        0x400
#define NLM_F_APPEND        0x800
/* on a DEL */
#define NLM_F_NONREC        0x100
#define NLM_F_BULK          0x200
/* on an ERROR */
#define NLM_F_CAPPED        0x100
#define NLM_F_ACK_TLVS      0x200

enum { NLMSGERR_ATTR_MSG = 1, NLMSGERR_ATTR_OFFS = 2, NLMSGERR_ATTR_MISS_TYPE = 5, NLMSGERR_ATTR_MISS_NEST = 6 };

/* protocols */
enum {
	NETLINK_PROTO_ROUTE = 0, NETLINK_PROTO_SOCK_DIAG = 4, NETLINK_PROTO_NETFILTER = 12,
	NETLINK_PROTO_UEVENT = 15, NETLINK_PROTO_GENERIC = 16,
};

/* SOL_NETLINK options */
enum {
	NETLINK_ADD_MEMBERSHIP = 1, NETLINK_DROP_MEMBERSHIP = 2, NETLINK_PKTINFO = 3,
	NETLINK_BROADCAST_ERROR = 4, NETLINK_NO_ENOBUFS = 5, NETLINK_LISTEN_ALL_NSID = 8,
	NETLINK_LIST_MEMBERSHIPS = 9, NETLINK_CAP_ACK = 10, NETLINK_EXT_ACK = 11,
	NETLINK_GET_STRICT_CHK = 12,
};

#endif
