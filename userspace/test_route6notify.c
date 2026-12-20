/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* IPv6 route changes over rtnetlink as NetworkManager and `ip monitor` see
 * them. Linux: when root adds an IPv6 route (RTM_NEWROUTE), every netlink
 * socket of that network namespace that joined RTNLGRP_IPV6_ROUTE gets an
 * RTM_NEWROUTE for it, the asking socket too, before its ack: sent by the
 * kernel (port 0), carrying the request's sequence number, with the prefix
 * masked to its length. Deleting it (RTM_DELROUTE) sends an RTM_DELROUTE.
 * A listener in another namespace hears nothing. A dump (`ip -6 route`)
 * lists the route, every IPv6 route with a router preference (RTA_PREF,
 * medium), which `ip -6 route` prints as "pref medium". Run as root. Prints
 * FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef RTA_PREF
#define RTA_PREF 20
#endif

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static void put_attr(struct nlmsghdr *h, int type, const void *data, int len)
{
	struct rtattr *ra = (struct rtattr *)((char *)h + NLMSG_ALIGN(h->nlmsg_len));
	ra->rta_type = (unsigned short)type;
	ra->rta_len = (unsigned short)RTA_LENGTH(len);
	memcpy(RTA_DATA(ra), data, (size_t)len);
	h->nlmsg_len = NLMSG_ALIGN(h->nlmsg_len) + RTA_ALIGN(ra->rta_len);
}

static int nl_open(unsigned groups)
{
	int s = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	struct sockaddr_nl a = { .nl_family = AF_NETLINK, .nl_groups = groups };
	if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof a) < 0) return -1;
	return s;
}

/* send RTM_NEWROUTE/RTM_DELROUTE of dst/plen dev oif metric on s with seq */
static int route_send(int s, int type, const char *dst, int plen, int oif, unsigned metric, unsigned seq)
{
	struct { struct nlmsghdr h; struct rtmsg r; char attrs[128]; } req;
	memset(&req, 0, sizeof(req));
	req.h.nlmsg_len = NLMSG_LENGTH(sizeof(struct rtmsg));
	req.h.nlmsg_type = (unsigned short)type;
	req.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | (type == RTM_NEWROUTE ? NLM_F_CREATE | NLM_F_EXCL : 0);
	req.h.nlmsg_seq = seq;
	req.r.rtm_family = AF_INET6;
	req.r.rtm_dst_len = (unsigned char)plen;
	req.r.rtm_table = RT_TABLE_MAIN;
	req.r.rtm_protocol = RTPROT_STATIC;
	req.r.rtm_scope = RT_SCOPE_UNIVERSE;
	req.r.rtm_type = type == RTM_NEWROUTE ? RTN_UNICAST : RTN_UNSPEC;
	struct in6_addr a;
	inet_pton(AF_INET6, dst, &a);
	put_attr(&req.h, RTA_DST, &a, 16);
	put_attr(&req.h, RTA_OIF, &oif, 4);
	put_attr(&req.h, RTA_PRIORITY, &metric, 4);
	return send(s, &req, req.h.nlmsg_len, 0) < 0 ? -errno : 0;
}

typedef struct {
	int type, plen, oif, table, haspref, pref;
	unsigned metric, seq, sender;
	struct in6_addr dst;
} rt_t;

static void parse(struct nlmsghdr *h, rt_t *o)
{
	struct rtmsg *r = NLMSG_DATA(h);
	memset(o, 0, sizeof *o);
	o->type = h->nlmsg_type;
	o->seq = h->nlmsg_seq;
	o->plen = r->rtm_dst_len;
	o->table = r->rtm_table;
	int len = (int)RTM_PAYLOAD(h);
	for (struct rtattr *a = RTM_RTA(r); RTA_OK(a, len); a = RTA_NEXT(a, len)) {
		if (a->rta_type == RTA_DST) memcpy(&o->dst, RTA_DATA(a), 16);
		if (a->rta_type == RTA_OIF) memcpy(&o->oif, RTA_DATA(a), 4);
		if (a->rta_type == RTA_PRIORITY) memcpy(&o->metric, RTA_DATA(a), 4);
		if (a->rta_type == RTA_TABLE) memcpy(&o->table, RTA_DATA(a), 4);
		if (a->rta_type == RTA_PREF) { o->haspref = 1; o->pref = *(unsigned char *)RTA_DATA(a); }
	}
}

/* The first route message of type on s within ms that is for dst/plen, in
 * *out; with ack, also the ack's error in *ack (1 when none came). 1 found. */
static int wait_route(int s, int type, const char *dst, int plen, int ms, rt_t *out, int *ack)
{
	struct in6_addr want;
	inet_pton(AF_INET6, dst, &want);
	static char buf[16384];
	int found = 0;
	if (ack) *ack = 1;
	for (int t = 0; t < ms / 50; t++) {
		struct pollfd pf = { s, POLLIN, 0 };
		if (poll(&pf, 1, 50) <= 0) { if (found && (!ack || *ack != 1)) break; continue; }
		struct sockaddr_nl from;
		socklen_t fl = sizeof from;
		ssize_t n = recvfrom(s, buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
		if (n <= 0) break;
		for (struct nlmsghdr *h = (struct nlmsghdr *)buf; NLMSG_OK(h, (unsigned)n); h = NLMSG_NEXT(h, n)) {
			if (h->nlmsg_type == NLMSG_ERROR && ack) {
				*ack = ((struct nlmsgerr *)NLMSG_DATA(h))->error;
				if (!found) *ack = *ack ? *ack : 2;   /* 2: the ack came first */
				continue;
			}
			if (h->nlmsg_type != type || found) continue;
			rt_t r;
			parse(h, &r);
			r.sender = from.nl_pid;
			if (r.plen == plen && !memcmp(&r.dst, &want, 16)) { *out = r; found = 1; }
		}
		if (found && (!ack || *ack != 1)) break;
	}
	return found;
}

/* the error of the next ack on s, 1 when none comes in 2 s */
static int get_ack(int s)
{
	char buf[4096];
	struct pollfd pf = { s, POLLIN, 0 };
	while (poll(&pf, 1, 2000) > 0) {
		ssize_t n = recv(s, buf, sizeof buf, 0);
		if (n <= 0) break;
		for (struct nlmsghdr *h = (struct nlmsghdr *)buf; NLMSG_OK(h, (unsigned)n); h = NLMSG_NEXT(h, n))
			if (h->nlmsg_type == NLMSG_ERROR) return ((struct nlmsgerr *)NLMSG_DATA(h))->error;
	}
	return 1;
}

/* the route dst/plen in a dump of the IPv6 table, in *out; 1 when listed */
static int dumped(const char *dst, int plen, rt_t *out)
{
	struct in6_addr want;
	inet_pton(AF_INET6, dst, &want);
	struct { struct nlmsghdr h; struct rtmsg r; } req;
	memset(&req, 0, sizeof(req));
	req.h.nlmsg_len = sizeof(req);
	req.h.nlmsg_type = RTM_GETROUTE;
	req.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
	req.r.rtm_family = AF_INET6;
	int s = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	if (s < 0 || send(s, &req, sizeof req, 0) < 0) return 0;
	static char buf[65536];
	int found = 0, done = 0;
	while (!done) {
		ssize_t n = recv(s, buf, sizeof buf, 0);
		if (n <= 0) break;
		for (struct nlmsghdr *h = (struct nlmsghdr *)buf; NLMSG_OK(h, (unsigned)n); h = NLMSG_NEXT(h, n)) {
			if (h->nlmsg_type == NLMSG_DONE || h->nlmsg_type == NLMSG_ERROR) { done = 1; break; }
			if (h->nlmsg_type != RTM_NEWROUTE) continue;
			rt_t r;
			parse(h, &r);
			if (r.plen == plen && !memcmp(&r.dst, &want, 16)) { *out = r; found = 1; }
		}
	}
	close(s);
	return found;
}

static void set_up(const char *dev)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct ifreq r;
	memset(&r, 0, sizeof r);
	strncpy(r.ifr_name, dev, IFNAMSIZ - 1);
	if (ioctl(s, SIOCGIFFLAGS, &r) == 0) { r.ifr_flags |= IFF_UP; ioctl(s, SIOCSIFFLAGS, &r); }
	close(s);
}

static void child(void)
{
	set_up("lo");
	int lo = (int)if_nametoindex("lo");
	int l = nl_open(RTMGRP_IPV6_ROUTE), s = nl_open(0), me = nl_open(RTMGRP_IPV6_ROUTE);
	CHECK(l >= 0 && s >= 0 && me >= 0, "netlink sockets (errno %d)", errno);
	rt_t r;
	int ack = 0;

	/* added by another socket: the listener hears it, from the kernel */
	CHECK(route_send(s, RTM_NEWROUTE, "2001:db8:9::1", 64, lo, 77, 4242) == 0, "send RTM_NEWROUTE");
	ack = get_ack(s);
	CHECK(ack == 0, "it is added (ack %d)", ack);
	int got = wait_route(l, RTM_NEWROUTE, "2001:db8:9::", 64, 2000, &r, NULL);
	CHECK(got, "the listener gets RTM_NEWROUTE for 2001:db8:9::/64");
	if (got) {
		CHECK(r.sender == 0, "from the kernel (port %u)", r.sender);
		CHECK(r.seq == 4242, "with the request's sequence number (%u)", r.seq);
		CHECK(r.oif == lo && r.metric == 77 && r.table == RT_TABLE_MAIN,
		      "dev lo metric 77 table main (oif %d metric %u table %d)", r.oif, r.metric, r.table);
		CHECK(r.haspref && r.pref == 0, "pref medium (%d %d)", r.haspref, r.pref);
	}
	got = dumped("2001:db8:9::", 64, &r);
	CHECK(got, "a dump lists it");
	CHECK(got && r.haspref && r.pref == 0, "listed with pref medium");
	got = dumped("::1", 128, &r);
	CHECK(got && r.haspref && r.pref == 0, "::1 is listed with pref medium");

	/* added by a socket that listens too: it hears its own, then the ack */
	CHECK(route_send(me, RTM_NEWROUTE, "2001:db8:a::", 48, lo, 5, 77) == 0, "send a second RTM_NEWROUTE");
	got = wait_route(me, RTM_NEWROUTE, "2001:db8:a::", 48, 2000, &r, &ack);
	CHECK(got && ack == 0, "the asking listener hears its own change before the ack (got %d ack %d)", got, ack);
	CHECK(wait_route(l, RTM_NEWROUTE, "2001:db8:a::", 48, 2000, &r, NULL), "and the other listener too");

	/* deleted: RTM_DELROUTE */
	CHECK(route_send(s, RTM_DELROUTE, "2001:db8:9::", 64, lo, 77, 4343) == 0, "send RTM_DELROUTE");
	got = wait_route(l, RTM_DELROUTE, "2001:db8:9::", 64, 2000, &r, NULL);
	CHECK(got && r.seq == 4343 && r.metric == 77, "the listener gets RTM_DELROUTE (got %d seq %u)", got, r.seq);
	CHECK(!dumped("2001:db8:9::", 64, &r), "a dump no longer lists it");
	close(l);
	close(s);
	close(me);
}

int main(void)
{
	/* a listener here, in the first namespace: the child's changes are not ours */
	int outside = nl_open(RTMGRP_IPV6_ROUTE);
	pid_t c = fork();
	if (c == 0) {
		if (unshare(CLONE_NEWNET)) { printf("FAIL unshare (errno %d)\n", errno); _exit(1); }
		child();
		fflush(stdout);
		_exit(fails ? 1 : 0);
	}
	int st = 0;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) fails++;
	rt_t r;
	CHECK(!wait_route(outside, RTM_NEWROUTE, "2001:db8:9::", 64, 300, &r, NULL),
	      "a listener in another namespace hears nothing");
	printf(fails ? "FAIL\n" : "OK\n");
	return fails ? 1 : 0;
}
