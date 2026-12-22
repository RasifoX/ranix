/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* NETLINK_PKTINFO: recvmsg says to which multicast group a message went, 0 for
 * one sent to this socket alone. A reader that joined several groups cannot
 * tell a notification from an answer to somebody else without it, and libsystemd
 * drops what has none: systemd-networkd heard of no change to a card.
 * Last line OK, or the number of failures. */
#define _GNU_SOURCE
#include <errno.h>
#include <net/if.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/uio.h>

#ifndef SOL_NETLINK
#define SOL_NETLINK 270
#endif
#define WAIT_MS 3000

static int fails;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); fflush(stdout); fails++; } while (0)

/* what recvmsg told about one message */
struct got { int type, group, creds, order, trunc; size_t clen; };

static int next_msg(int fd, struct got *g, size_t room)
{
	static char buf[16384];
	char ctl[256] __attribute__((aligned(8)));
	struct pollfd p = { fd, POLLIN, 0 };
	struct iovec v = { buf, sizeof buf };
	struct sockaddr_nl from;
	struct msghdr m = { .msg_name = &from, .msg_namelen = sizeof from, .msg_iov = &v, .msg_iovlen = 1,
			    .msg_control = room ? ctl : NULL, .msg_controllen = room };
	memset(g, 0, sizeof *g);
	g->group = g->creds = -1;
	if (poll(&p, 1, WAIT_MS) != 1) return -1;
	ssize_t n = recvmsg(fd, &m, 0);
	if (n < (ssize_t)sizeof(struct nlmsghdr)) return -1;
	g->type = ((struct nlmsghdr *)buf)->nlmsg_type;
	g->trunc = (m.msg_flags & MSG_CTRUNC) != 0;
	g->clen = m.msg_controllen;
	int at = 0;
	for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c), at++) {
		if (c->cmsg_level == SOL_NETLINK && c->cmsg_type == NETLINK_PKTINFO) {
			struct nl_pktinfo i;
			if (c->cmsg_len != CMSG_LEN(sizeof i)) FAIL("length of the message: %zu", (size_t)c->cmsg_len);
			memcpy(&i, CMSG_DATA(c), sizeof i);
			g->group = (int)i.group;
			g->order = at;
		} else if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_CREDENTIALS) {
			g->creds = at;
		}
	}
	return 0;
}

static int nl(void)
{
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	struct sockaddr_nl a = { .nl_family = AF_NETLINK };
	if (fd < 0 || bind(fd, (void *)&a, sizeof a)) { perror("netlink"); return -1; }
	return fd;
}

static int opt(int fd, int o, int v) { return setsockopt(fd, SOL_NETLINK, o, &v, sizeof v) ? -errno : 0; }

static int opt_is(int fd)
{
	int v = -1;
	socklen_t l = sizeof v;
	return getsockopt(fd, SOL_NETLINK, NETLINK_PKTINFO, &v, &l) ? -errno : v;
}

/* one link by its number: an answer to this socket alone */
static void ask_link(int fd, int index)
{
	struct { struct nlmsghdr h; struct ifinfomsg i; } q = {
		.h = { .nlmsg_len = sizeof q, .nlmsg_type = RTM_GETLINK, .nlmsg_flags = NLM_F_REQUEST, .nlmsg_seq = 7 },
		.i = { .ifi_family = AF_UNSPEC, .ifi_index = index } };
	if (send(fd, &q, sizeof q, 0) != (ssize_t)sizeof q) FAIL("ask: %s", strerror(errno));
}

/* the loopback of a namespace of our own goes up or down: a notification */
static void lo_up(int up)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct ifreq r;
	memset(&r, 0, sizeof r);
	strcpy(r.ifr_name, "lo");
	if (ioctl(s, SIOCGIFFLAGS, &r)) FAIL("flags: %s", strerror(errno));
	r.ifr_flags = (short)(up ? r.ifr_flags | IFF_UP : r.ifr_flags & ~IFF_UP);
	if (ioctl(s, SIOCSIFFLAGS, &r)) FAIL("set flags: %s", strerror(errno));
	close(s);
}

static int until(int fd, int type, struct got *g, size_t room)
{
	for (int i = 0; i < 50; i++) {
		if (next_msg(fd, g, room)) return -1;
		if (g->type == type) return 0;
	}
	return -1;
}

int main(void)
{
	struct got g;
	int one = 1, fd;

	if (unshare(CLONE_NEWNET) && unshare(CLONE_NEWUSER | CLONE_NEWNET)) { printf("SKIP: no network namespace of our own\nOK\n"); return 0; }
	fd = nl();
	if (fd < 0) return 1;
	if (opt_is(fd) != 0) FAIL("off by default: %d", opt_is(fd));
	ask_link(fd, 1);
	if (until(fd, RTM_NEWLINK, &g, 256)) FAIL("no answer");
	else if (g.group != -1 || g.clen) FAIL("not asked for, and there: group %d, %zu bytes", g.group, g.clen);

	if (opt(fd, NETLINK_PKTINFO, 1)) FAIL("the option is refused");
	if (opt_is(fd) != 1) FAIL("the option reads back %d", opt_is(fd));
	ask_link(fd, 1);
	if (until(fd, RTM_NEWLINK, &g, 256)) FAIL("no answer");
	else if (g.group != 0) FAIL("an answer has group %d", g.group);

	if (opt(fd, NETLINK_ADD_MEMBERSHIP, RTNLGRP_LINK)) FAIL("cannot join");
	lo_up(1);
	if (until(fd, RTM_NEWLINK, &g, 256)) FAIL("no notification");
	else if (g.group != RTNLGRP_LINK) FAIL("a notification has group %d", g.group);

	/* beside the credentials, in Linux's order */
	if (setsockopt(fd, SOL_SOCKET, SO_PASSCRED, &one, sizeof one)) FAIL("SO_PASSCRED: %s", strerror(errno));
	lo_up(0);
	if (until(fd, RTM_NEWLINK, &g, 256)) FAIL("no second notification");
	else if (g.group != RTNLGRP_LINK || g.creds < 0 || g.order > g.creds)
		FAIL("with credentials: group %d at %d, they at %d", g.group, g.order, g.creds);

	/* room for the first only, and no room at all */
	lo_up(1);
	if (until(fd, RTM_NEWLINK, &g, CMSG_SPACE(sizeof(struct nl_pktinfo)))) FAIL("no third notification");
	else if (g.group != RTNLGRP_LINK || g.creds >= 0 || !g.trunc) FAIL("little room: group %d, creds %d, cut %d", g.group, g.creds, g.trunc);
	lo_up(0);
	if (until(fd, RTM_NEWLINK, &g, 0)) FAIL("no fourth notification");
	else if (!g.trunc || g.clen) FAIL("no room: cut %d, %zu bytes", g.trunc, g.clen);

	if (opt(fd, NETLINK_PKTINFO, 0) || opt_is(fd) != 0) FAIL("cannot turn it off");
	printf(fails ? "FAIL (%d)\n" : "OK\n", fails);
	return fails != 0;
}
