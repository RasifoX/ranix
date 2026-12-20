/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Raw ICMPv6 sockets as NetworkManager's router discovery (libndp) uses them.
 * Linux (RFC 3542, ipv6(7), icmp6(7)): every ICMPv6 message the machine takes
 * in is offered to every raw ICMPv6 socket, also the ones the kernel answers
 * or acts on itself (an echo request, a router advertisement); the
 * ICMP6_FILTER option (level IPPROTO_ICMPV6, a 256-bit mask, a set bit blocks
 * that type) passes everything until set and reads back as set.
 * IPV6_RECVPKTINFO and IPV6_RECVHOPLIMIT make recvmsg add IPV6_PKTINFO (the
 * destination address and the arriving interface) and IPV6_HOPLIMIT (the hop
 * limit the packet came with) at level IPPROTO_IPV6; the source address has
 * the interface as scope id when it is link-local. IPV6_MULTICAST_HOPS reads
 * 1 and IPV6_UNICAST_HOPS 64 until set, -1 sets them back, past 255 is
 * EINVAL; IPV6_MULTICAST_IF takes an interface; IPV6_JOIN_GROUP takes a
 * multicast group only (EINVAL), twice is EADDRINUSE, IPV6_LEAVE_GROUP of a
 * group not joined EADDRNOTAVAIL. A multicast sent on an interface comes back
 * to this machine's own sockets when the interface is in the group (all-nodes
 * always). Here a router advertisement and a router solicitation go out to
 * ff02::1 with hop limit 255: a socket filtering for advertisements gets only
 * the advertisement, with hop limit 255, ff02::1 and the interface in its
 * control messages; one with no filter gets both. Runs on the first device
 * that is not lo (eth0 here, a dummy with multicast on, on Linux). Run as
 * root. Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/icmp6.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static int ifx;

static int geti(int s, int lv, int opt)
{
	int v = -12345;
	socklen_t l = sizeof v;
	if (getsockopt(s, lv, opt, &v, &l) < 0) return -10000 - errno;
	return v;
}

static int seti(int s, int lv, int opt, int v)
{
	return setsockopt(s, lv, opt, &v, sizeof v) < 0 ? -errno : 0;
}

static int group(int s, int opt, const char *g)
{
	struct ipv6_mreq m;
	memset(&m, 0, sizeof m);
	inet_pton(AF_INET6, g, &m.ipv6mr_multiaddr);
	m.ipv6mr_interface = (unsigned)ifx;
	return setsockopt(s, IPPROTO_IPV6, opt, &m, sizeof m) < 0 ? -errno : 0;
}

static int send_type(int s, int type, const char *dst)
{
	unsigned char m[16];
	memset(m, 0, sizeof m);
	m[0] = (unsigned char)type;
	if (type == ND_ROUTER_ADVERT) m[4] = 64;   /* current hop limit; router lifetime 0: no default route */
	struct sockaddr_in6 a;
	memset(&a, 0, sizeof a);
	a.sin6_family = AF_INET6;
	inet_pton(AF_INET6, dst, &a.sin6_addr);
	a.sin6_scope_id = (unsigned)ifx;
	size_t n = type == ND_ROUTER_ADVERT ? 16 : 8;
	return sendto(s, m, n, 0, (struct sockaddr *)&a, sizeof a) == (ssize_t)n ? 0 : -errno;
}

struct got { int type, hops, ifindex, scope, ncmsg; struct in6_addr dst, src; };

/* the next message within ms: its type and what the control messages said */
static int recv_one(int s, int ms, struct got *g)
{
	memset(g, 0, sizeof *g);
	g->type = g->hops = g->ifindex = -1;
	struct pollfd p = { s, POLLIN, 0 };
	if (poll(&p, 1, ms) != 1) return -1;
	unsigned char buf[1500];
	char ctl[256];
	struct sockaddr_in6 from;
	struct iovec iov = { buf, sizeof buf };
	struct msghdr mh;
	memset(&mh, 0, sizeof mh);
	mh.msg_name = &from; mh.msg_namelen = sizeof from;
	mh.msg_iov = &iov; mh.msg_iovlen = 1;
	mh.msg_control = ctl; mh.msg_controllen = sizeof ctl;
	ssize_t n = recvmsg(s, &mh, 0);
	if (n < 4) return -1;
	g->type = buf[0];
	g->src = from.sin6_addr;
	g->scope = (int)from.sin6_scope_id;
	for (struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c)) {
		g->ncmsg++;
		if (c->cmsg_level != IPPROTO_IPV6) continue;
		if (c->cmsg_type == IPV6_HOPLIMIT) memcpy(&g->hops, CMSG_DATA(c), sizeof(int));
		if (c->cmsg_type == IPV6_PKTINFO) {
			struct in6_pktinfo pi;
			memcpy(&pi, CMSG_DATA(c), sizeof pi);
			g->dst = pi.ipi6_addr;
			g->ifindex = (int)pi.ipi6_ifindex;
		}
	}
	return 0;
}

/* the next message of this type within ms, others skipped (a real network
 * may send its own) */
static int recv_type(int s, int type, int ms, struct got *g)
{
	for (int i = 0; i < 64; i++) {
		if (recv_one(s, ms, g) < 0) return -1;
		if (g->type == type) return 0;
	}
	return -1;
}

int main(void)
{
	char name[IF_NAMESIZE] = "";
	struct if_nameindex *l = if_nameindex();
	for (struct if_nameindex *p = l; p && p->if_index; p++)
		if (strcmp(p->if_name, "lo")) { strcpy(name, p->if_name); break; }
	if_freenameindex(l);
	if (!name[0]) { printf("FAIL no device but lo\n"); return 1; }
	ifx = (int)if_nametoindex(name);
	printf("on %s (ifindex %d)\n", name, ifx);

	int rx = socket(AF_INET6, SOCK_RAW, IPPROTO_ICMPV6);
	int all = socket(AF_INET6, SOCK_RAW, IPPROTO_ICMPV6);
	int tx = socket(AF_INET6, SOCK_RAW, IPPROTO_ICMPV6);
	if (rx < 0 || all < 0 || tx < 0) { printf("FAIL socket (errno %d)\n", errno); return 1; }

	/* ICMP6_FILTER: all pass until set, then exactly what was set */
	struct icmp6_filter f, back;
	socklen_t fl = sizeof back;
	memset(&back, 0xaa, sizeof back);
	CHECK(getsockopt(rx, IPPROTO_ICMPV6, ICMP6_FILTER, &back, &fl) == 0 && fl == sizeof back,
	      "getsockopt ICMP6_FILTER (errno %d, len %u)", errno, (unsigned)fl);
	int passall = 1;
	for (int t = 0; t < 256; t++) if (ICMP6_FILTER_WILLBLOCK(t, &back)) passall = 0;
	CHECK(passall, "the default filter passes every type");
	ICMP6_FILTER_SETBLOCKALL(&f);
	ICMP6_FILTER_SETPASS(ND_ROUTER_ADVERT, &f);
	CHECK(setsockopt(rx, IPPROTO_ICMPV6, ICMP6_FILTER, &f, sizeof f) == 0, "setsockopt ICMP6_FILTER (errno %d)", errno);
	fl = sizeof back;
	CHECK(getsockopt(rx, IPPROTO_ICMPV6, ICMP6_FILTER, &back, &fl) == 0 && !memcmp(&f, &back, sizeof f),
	      "ICMP6_FILTER reads back as set");

	/* receive options */
	CHECK(geti(rx, IPPROTO_IPV6, IPV6_RECVPKTINFO) == 0, "IPV6_RECVPKTINFO starts off (%d)", geti(rx, IPPROTO_IPV6, IPV6_RECVPKTINFO));
	CHECK(seti(rx, IPPROTO_IPV6, IPV6_RECVPKTINFO, 1) == 0, "set IPV6_RECVPKTINFO");
	CHECK(seti(rx, IPPROTO_IPV6, IPV6_RECVHOPLIMIT, 1) == 0, "set IPV6_RECVHOPLIMIT");
	CHECK(geti(rx, IPPROTO_IPV6, IPV6_RECVPKTINFO) == 1, "IPV6_RECVPKTINFO reads 1");
	CHECK(geti(rx, IPPROTO_IPV6, IPV6_RECVHOPLIMIT) == 1, "IPV6_RECVHOPLIMIT reads 1");

	/* send options */
	CHECK(geti(tx, IPPROTO_IPV6, IPV6_MULTICAST_HOPS) == 1, "IPV6_MULTICAST_HOPS starts at 1 (%d)", geti(tx, IPPROTO_IPV6, IPV6_MULTICAST_HOPS));
	CHECK(geti(tx, IPPROTO_IPV6, IPV6_UNICAST_HOPS) == 64, "IPV6_UNICAST_HOPS starts at 64 (%d)", geti(tx, IPPROTO_IPV6, IPV6_UNICAST_HOPS));
	CHECK(seti(tx, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, 256) == -EINVAL, "IPV6_MULTICAST_HOPS 256 is EINVAL");
	CHECK(seti(tx, IPPROTO_IPV6, IPV6_UNICAST_HOPS, 255) == 0, "set IPV6_UNICAST_HOPS 255");
	CHECK(geti(tx, IPPROTO_IPV6, IPV6_UNICAST_HOPS) == 255, "IPV6_UNICAST_HOPS reads 255");
	CHECK(seti(tx, IPPROTO_IPV6, IPV6_UNICAST_HOPS, -1) == 0 && geti(tx, IPPROTO_IPV6, IPV6_UNICAST_HOPS) == 64,
	      "IPV6_UNICAST_HOPS -1 is the default again");
	CHECK(seti(tx, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, 255) == 0, "set IPV6_MULTICAST_HOPS 255");
	CHECK(geti(tx, IPPROTO_IPV6, IPV6_MULTICAST_HOPS) == 255, "IPV6_MULTICAST_HOPS reads 255");
	CHECK(seti(tx, IPPROTO_IPV6, IPV6_MULTICAST_IF, ifx) == 0, "set IPV6_MULTICAST_IF");
	CHECK(geti(tx, IPPROTO_IPV6, IPV6_MULTICAST_IF) == ifx, "IPV6_MULTICAST_IF reads %d (%d)", ifx, geti(tx, IPPROTO_IPV6, IPV6_MULTICAST_IF));
	CHECK(seti(tx, IPPROTO_IPV6, IPV6_MULTICAST_IF, 99999) == -ENODEV, "IPV6_MULTICAST_IF of no interface is ENODEV");
	CHECK(group(tx, IPV6_JOIN_GROUP, "ff02::2") == 0, "join ff02::2");
	CHECK(group(tx, IPV6_JOIN_GROUP, "ff02::2") == -EADDRINUSE, "join ff02::2 again is EADDRINUSE");
	CHECK(group(tx, IPV6_JOIN_GROUP, "fe80::1") == -EINVAL, "join a unicast address is EINVAL");
	CHECK(group(tx, IPV6_LEAVE_GROUP, "ff02::2") == 0, "leave ff02::2");
	CHECK(group(tx, IPV6_LEAVE_GROUP, "ff02::2") == -EADDRNOTAVAIL, "leave it again is EADDRNOTAVAIL");

	/* a new link-local address may still be tentative: retry the first send */
	int rc = -1;
	for (int i = 0; i < 50 && rc; i++) { rc = send_type(tx, ND_ROUTER_SOLICIT, "ff02::1"); if (rc) usleep(100000); }
	CHECK(rc == 0, "send a router solicitation to ff02::1 (errno %d)", -rc);
	CHECK(send_type(tx, ND_ROUTER_ADVERT, "ff02::1") == 0, "send a router advertisement to ff02::1");

	struct got g;
	CHECK(recv_type(rx, ND_ROUTER_ADVERT, 3000, &g) == 0, "the filtered socket gets the advertisement");
	if (g.type == ND_ROUTER_ADVERT) {
		char a[64];
		inet_ntop(AF_INET6, &g.dst, a, sizeof a);
		CHECK(g.hops == 255, "IPV6_HOPLIMIT 255 (%d)", g.hops);
		CHECK(g.ifindex == ifx, "IPV6_PKTINFO interface %d (%d)", ifx, g.ifindex);
		CHECK(!strcmp(a, "ff02::1"), "IPV6_PKTINFO address ff02::1 (%s)", a);
		CHECK(IN6_IS_ADDR_LINKLOCAL(&g.src) && g.scope == ifx, "from a link-local address scoped to %d (%d)", ifx, g.scope);
	}
	struct got h;
	CHECK(recv_one(rx, 300, &h) < 0 || h.type == ND_ROUTER_ADVERT,
	      "the filtered socket gets nothing else (type %d)", h.type);
	CHECK(recv_type(all, ND_ROUTER_SOLICIT, 3000, &g) == 0, "the socket with no filter gets the solicitation");
	CHECK(g.ncmsg == 0, "and no control messages it did not ask for (%d)", g.ncmsg);
	CHECK(recv_type(all, ND_ROUTER_ADVERT, 3000, &g) == 0, "and the advertisement");

	/* an echo request the kernel answers reaches raw sockets as well */
	ICMP6_FILTER_SETBLOCKALL(&f);
	ICMP6_FILTER_SETPASS(ICMP6_ECHO_REQUEST, &f);
	CHECK(setsockopt(all, IPPROTO_ICMPV6, ICMP6_FILTER, &f, sizeof f) == 0, "filter for echo requests");
	CHECK(send_type(tx, ICMP6_ECHO_REQUEST, "ff02::1") == 0, "send an echo request to ff02::1");
	CHECK(recv_type(all, ICMP6_ECHO_REQUEST, 3000, &g) == 0, "a raw socket gets the echo request");
	CHECK(recv_type(tx, ICMP6_ECHO_REPLY, 3000, &g) == 0, "and the sender gets the reply");

	printf(fails ? "FAIL\n" : "OK\n");
	return fails ? 1 : 0;
}
