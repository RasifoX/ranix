/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* rtnetlink tells of addresses and IPv4 routes that come and go: RTM_NEWADDR
 * and RTM_DELADDR on RTNLGRP_IPV4_IFADDR and RTNLGRP_IPV6_IFADDR, RTM_NEWROUTE
 * and RTM_DELROUTE on RTNLGRP_IPV4_ROUTE, from the kernel, to every socket of
 * the namespace that joined and to none of another. systemd-networkd takes an
 * address as set only when this message comes. Addresses are tried on the
 * loopback of a new network namespace; the route on the first other device, if
 * the machine has one, which lends an address for it when it has none.
 * Last line OK, or the number of failures. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

static int fails;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); fflush(stdout); fails++; } while (0)

static int listener(int group)
{
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	struct sockaddr_nl me = { .nl_family = AF_NETLINK };
	/* bound: Linux passes over a socket with no port when the kernel speaks */
	if (fd < 0 || bind(fd, (void *)&me, sizeof me) || setsockopt(fd, 270, NETLINK_ADD_MEMBERSHIP, &group, sizeof group)) FAIL("join %d: %s", group, strerror(errno));
	return fd;
}

struct req { struct nlmsghdr h; union { struct ifaddrmsg a; struct rtmsg r; } b; char at[128]; };

static void put(struct req *q, int type, const void *p, int n)
{
	struct rtattr *a = (void *)((char *)q + NLMSG_ALIGN(q->h.nlmsg_len));
	a->rta_type = type;
	a->rta_len = RTA_LENGTH(n);
	memcpy(RTA_DATA(a), p, n);
	q->h.nlmsg_len = NLMSG_ALIGN(q->h.nlmsg_len) + RTA_ALIGN(a->rta_len);
}

/* the request's own answer: 0 or -errno */
static int ask(struct req *q)
{
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE), r = -EIO;
	struct { struct nlmsghdr h; struct nlmsgerr e; char more[512]; } a;
	q->h.nlmsg_flags |= NLM_F_REQUEST | NLM_F_ACK;
	q->h.nlmsg_seq = 7;
	struct pollfd p = { fd, POLLIN, 0 };
	if (send(fd, q, q->h.nlmsg_len, 0) == (ssize_t)q->h.nlmsg_len && poll(&p, 1, 3000) == 1 &&
	    recv(fd, &a, sizeof a, 0) > 0 && a.h.nlmsg_type == NLMSG_ERROR) r = a.e.error;
	close(fd);
	return r;
}

/* wait for a message of this type about this address or destination */
static int heard(int fd, int type, int attr, const void *want, int n, int plen, unsigned index, int ms)
{
	static char buf[16384];
	struct pollfd p = { fd, POLLIN, 0 };
	while (poll(&p, 1, ms) == 1) {
		struct sockaddr_nl from;
		socklen_t fl = sizeof from;
		int len = recvfrom(fd, buf, sizeof buf, 0, (void *)&from, &fl);
		for (struct nlmsghdr *h = (void *)buf; len > 0 && NLMSG_OK(h, (unsigned)len); h = NLMSG_NEXT(h, len)) {
			if (h->nlmsg_type != type) continue;
			int isaddr = type == RTM_NEWADDR || type == RTM_DELADDR;
			struct ifaddrmsg *i = NLMSG_DATA(h);
			struct rtmsg *r = NLMSG_DATA(h);
			struct rtattr *a = isaddr ? IFA_RTA(i) : RTM_RTA(r);
			int al = isaddr ? IFA_PAYLOAD(h) : RTM_PAYLOAD(h);
			int hit = 0;
			unsigned oif = isaddr ? i->ifa_index : 0;
			for (; RTA_OK(a, al); a = RTA_NEXT(a, al)) {
				if (a->rta_type == attr && RTA_PAYLOAD(a) == (unsigned)n && !memcmp(RTA_DATA(a), want, n)) hit = 1;
				if (!isaddr && a->rta_type == RTA_OIF) memcpy(&oif, RTA_DATA(a), 4);
			}
			if (!hit) continue;
			if (from.nl_pid) FAIL("message %d is from port %u, not the kernel", type, from.nl_pid);
			if ((isaddr ? i->ifa_prefixlen : r->rtm_dst_len) != plen) FAIL("message %d: prefix length", type);
			if (oif != index) FAIL("message %d: device %u, want %u", type, oif, index);
			if (h->nlmsg_flags & NLM_F_MULTI) FAIL("message %d is marked as part of a dump", type);
			return 1;
		}
	}
	return 0;
}

static int addr(int type, int fam, const char *text, int plen, unsigned index, int flags)
{
	unsigned char a[16];
	int n = fam == AF_INET ? 4 : 16;
	inet_pton(fam, text, a);
	struct req q = { .h = { .nlmsg_len = NLMSG_LENGTH(sizeof q.b.a), .nlmsg_type = type, .nlmsg_flags = flags } };
	q.b.a = (struct ifaddrmsg){ .ifa_family = fam, .ifa_prefixlen = plen, .ifa_index = index };
	put(&q, IFA_LOCAL, a, n);
	put(&q, IFA_ADDRESS, a, n);
	return ask(&q);
}

static void one_addr(int group, int fam, const char *text, int plen, unsigned lo, int other)
{
	unsigned char a[16];
	int n = fam == AF_INET ? 4 : 16, r;
	inet_pton(fam, text, a);
	int fd = listener(group);
	if ((r = addr(RTM_NEWADDR, fam, text, plen, lo, NLM_F_CREATE | NLM_F_EXCL))) FAIL("add %s: %s", text, strerror(-r));
	if (!heard(fd, RTM_NEWADDR, IFA_ADDRESS, a, n, plen, lo, 3000)) FAIL("nobody told of %s coming", text);
	if ((r = addr(RTM_NEWADDR, fam, text, plen, lo, NLM_F_CREATE | NLM_F_REPLACE))) FAIL("replace %s: %s", text, strerror(-r));
	if (!heard(fd, RTM_NEWADDR, IFA_ADDRESS, a, n, plen, lo, 3000)) FAIL("nobody told of %s set again", text);
	if (addr(RTM_NEWADDR, fam, text, plen, lo, NLM_F_CREATE | NLM_F_EXCL) != -EEXIST) FAIL("%s added twice", text);
	if (heard(fd, RTM_NEWADDR, IFA_ADDRESS, a, n, plen, lo, 200)) FAIL("told of a refused %s", text);
	if ((r = addr(RTM_DELADDR, fam, text, plen, lo, 0))) FAIL("delete %s: %s", text, strerror(-r));
	if (!heard(fd, RTM_DELADDR, IFA_ADDRESS, a, n, plen, lo, 3000)) FAIL("nobody told of %s going", text);
	if (heard(other, RTM_NEWADDR, IFA_ADDRESS, a, n, plen, lo, 200)) FAIL("another namespace told of %s", text);
	close(fd);
}

static void route(void)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0), r, lent = 0;
	struct ifreq f;
	unsigned index = 0;
	struct if_nameindex *l = if_nameindex();
	for (struct if_nameindex *i = l; i && i->if_index && !index; i++) {
		memset(&f, 0, sizeof f);
		strcpy(f.ifr_name, i->if_name);
		if (ioctl(s, SIOCGIFFLAGS, &f) || (f.ifr_flags & IFF_LOOPBACK)) continue;
		f.ifr_flags |= IFF_UP;
		if (ioctl(s, SIOCSIFFLAGS, &f)) continue;
		index = i->if_index;
		if (ioctl(s, SIOCGIFADDR, &f)) lent = !addr(RTM_NEWADDR, AF_INET, "192.0.2.77", 24, index, NLM_F_CREATE | NLM_F_EXCL);
	}
	close(s);
	if (!index) { printf("no other device: the route part is left out\n"); return; }
	struct in_addr d;
	inet_pton(AF_INET, "198.51.100.0", &d);
	int fd = listener(RTNLGRP_IPV4_ROUTE);
	for (int del = 0; del < 2; del++) {
		int type = del ? RTM_DELROUTE : RTM_NEWROUTE;
		struct req q = { .h = { .nlmsg_len = NLMSG_LENGTH(sizeof q.b.r), .nlmsg_type = type,
					.nlmsg_flags = del ? 0 : NLM_F_CREATE | NLM_F_EXCL } };
		q.b.r = (struct rtmsg){ .rtm_family = AF_INET, .rtm_dst_len = 24, .rtm_table = RT_TABLE_MAIN,
					.rtm_protocol = RTPROT_STATIC, .rtm_scope = RT_SCOPE_LINK, .rtm_type = RTN_UNICAST };
		put(&q, RTA_DST, &d, 4);
		put(&q, RTA_OIF, &index, 4);
		if ((r = ask(&q))) FAIL("route, type %d: %s", type, strerror(-r));
		if (!heard(fd, type, RTA_DST, &d, 4, 24, index, 3000)) FAIL("nobody told of the route, type %d", type);
	}
	close(fd);
	if (lent) addr(RTM_DELADDR, AF_INET, "192.0.2.77", 24, index, 0);
}

int main(void)
{
	route();
	int other4 = listener(RTNLGRP_IPV4_IFADDR), other6 = listener(RTNLGRP_IPV6_IFADDR);
	if (unshare(CLONE_NEWNET)) { printf("FAIL unshare: %s\n", strerror(errno)); return 1; }
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct ifreq f = { .ifr_name = "lo", .ifr_flags = IFF_UP };
	if (ioctl(s, SIOCSIFFLAGS, &f)) FAIL("lo up: %s", strerror(errno));
	unsigned lo = if_nametoindex("lo");
	/* its own 127.0.0.1 goes first: a device here has one IPv4 address */
	addr(RTM_DELADDR, AF_INET, "127.0.0.1", 8, lo, 0);
	one_addr(RTNLGRP_IPV4_IFADDR, AF_INET, "192.0.2.9", 24, lo, other4);
	one_addr(RTNLGRP_IPV6_IFADDR, AF_INET6, "2001:db8::9", 64, lo, other6);
	if (fails) printf("FAILED %d\n", fails); else printf("OK\n");
	return fails != 0;
}
