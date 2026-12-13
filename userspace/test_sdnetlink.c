/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * rtnetlink the way systemd's sd-netlink uses it (networkd, resolved, udev's
 * link lookups, coredump): SO_PROTOCOL, NETLINK_EXT_ACK, NETLINK_GET_STRICT_CHK,
 * NETLINK_PKTINFO, bind, getsockname, NETLINK_LIST_MEMBERSHIPS (its size with
 * no buffer, then the bits), an RTM_GETLINK request for lo, then a
 * MSG_PEEK|MSG_TRUNC recvmsg with no buffer to size the answer and the real
 * recvmsg with room for the pktinfo cmsg. Each step as Linux answers it; they
 * failed with EFAULT ("Failed to get link information: Bad address").
 * FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef NETLINK_EXT_ACK
#define NETLINK_EXT_ACK 11
#endif
#ifndef NETLINK_GET_STRICT_CHK
#define NETLINK_GET_STRICT_CHK 12
#endif
static int bad;
#define STEP(cond, what) do { if (!(cond)) { printf("FAIL %s: %s\n", what, strerror(errno)); bad = 1; } } while (0)

int main(void)
{
	int one = 1, proto = -1;
	socklen_t pl = sizeof proto;
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_ROUTE);
	if (fd < 0) { printf("FAIL socket: %s\nFAIL\n", strerror(errno)); return 1; }
	STEP(getsockopt(fd, SOL_SOCKET, SO_PROTOCOL, &proto, &pl) == 0 && proto == NETLINK_ROUTE, "SO_PROTOCOL");
	STEP(setsockopt(fd, SOL_NETLINK, NETLINK_EXT_ACK, &one, sizeof one) == 0, "NETLINK_EXT_ACK");
	STEP(setsockopt(fd, SOL_NETLINK, NETLINK_GET_STRICT_CHK, &one, sizeof one) == 0, "NETLINK_GET_STRICT_CHK");
	STEP(setsockopt(fd, SOL_NETLINK, NETLINK_PKTINFO, &one, sizeof one) == 0, "NETLINK_PKTINFO");
	struct sockaddr_nl sa = { .nl_family = AF_NETLINK };
	STEP(bind(fd, (struct sockaddr *)&sa, sizeof sa) == 0, "bind");
	socklen_t al = sizeof sa;
	STEP(getsockname(fd, (struct sockaddr *)&sa, &al) == 0 && al == sizeof sa, "getsockname");
	/* the joined groups: their size first (no buffer), then the bits */
	socklen_t gl = 0;
	STEP(getsockopt(fd, SOL_NETLINK, NETLINK_LIST_MEMBERSHIPS, NULL, &gl) == 0 && gl % 4 == 0, "NETLINK_LIST_MEMBERSHIPS size");
	int grp = RTNLGRP_LINK;
	STEP(setsockopt(fd, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP, &grp, sizeof grp) == 0, "NETLINK_ADD_MEMBERSHIP");
	uint32_t bits[16] = { 0 };
	socklen_t bl = sizeof bits;
	STEP(getsockopt(fd, SOL_NETLINK, NETLINK_LIST_MEMBERSHIPS, bits, &bl) == 0 && (bits[0] & (1u << (RTNLGRP_LINK - 1))), "NETLINK_LIST_MEMBERSHIPS bits");
	setsockopt(fd, SOL_NETLINK, NETLINK_DROP_MEMBERSHIP, &grp, sizeof grp);
	struct { struct nlmsghdr h; struct ifinfomsg i; } req;
	memset(&req, 0, sizeof req);
	req.h.nlmsg_len = sizeof req;
	req.h.nlmsg_type = RTM_GETLINK;
	req.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
	req.h.nlmsg_seq = 1;
	req.i.ifi_family = AF_UNSPEC;
	req.i.ifi_index = (int)if_nametoindex("lo");
	struct sockaddr_nl to = { .nl_family = AF_NETLINK };
	struct iovec sv = { &req, sizeof req };
	struct msghdr sm = { .msg_name = &to, .msg_namelen = sizeof to, .msg_iov = &sv, .msg_iovlen = 1 };
	STEP(sendmsg(fd, &sm, MSG_NOSIGNAL) == (ssize_t)sizeof req, "sendmsg RTM_GETLINK");
	usleep(100000);
	/* sd-netlink: the size first, peeking with no buffer */
	union { struct cmsghdr c; char b[CMSG_SPACE(sizeof(struct nl_pktinfo))]; } ctl;
	struct iovec pv = { NULL, 0 };
	struct msghdr pm = { .msg_iov = &pv, .msg_iovlen = 1, .msg_control = &ctl, .msg_controllen = sizeof ctl };
	ssize_t sz = recvmsg(fd, &pm, MSG_PEEK | MSG_TRUNC);
	STEP(sz > (ssize_t)sizeof(struct nlmsghdr), "recvmsg MSG_PEEK|MSG_TRUNC sizing");
	static char buf[65536];
	struct iovec rv = { buf, sizeof buf };
	struct msghdr rm = { .msg_iov = &rv, .msg_iovlen = 1, .msg_control = &ctl, .msg_controllen = sizeof ctl };
	ssize_t n = recvmsg(fd, &rm, MSG_TRUNC);
	STEP(n == sz, "recvmsg the answer");
	struct nlmsghdr *h = (struct nlmsghdr *)buf;
	if (n > 0 && h->nlmsg_type != RTM_NEWLINK) { printf("FAIL answer type %u\n", h->nlmsg_type); bad = 1; }
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
