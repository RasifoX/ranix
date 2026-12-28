/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* IP_PKTINFO and IP_RECVTTL (ip(7)): a datagram socket on all addresses learns
 * from recvmsg which address and interface an IPv4 datagram came for, and its
 * TTL; not before it asks, nor after it takes that back; a peek changes
 * nothing. An IPv6 socket that asked with IPV6_RECVPKTINFO is told the IPv4
 * address v4-mapped. Last line OK, or the number of failures. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

static int fails, tx;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); fflush(stdout); fails++; } while (0)

struct got { int n4, nttl, n6, ttl; struct in_pktinfo p4; struct in6_pktinfo p6; };

static struct got take(int s, const char *to, int port, const char *what)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = inet_addr(to) };
	struct pollfd p = { s, POLLIN, 0 };
	char b[8];
	union { char c[256]; struct cmsghdr h; } u;
	struct iovec v = { b, sizeof b };
	struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = u.c, .msg_controllen = sizeof u.c };
	struct got g;
	memset(&g, 0, sizeof g);
	if (sendto(tx, "x", 1, 0, (void *)&a, sizeof a) != 1) FAIL("%s: send: %s", what, strerror(errno));
	if (poll(&p, 1, 2000) != 1) { FAIL("%s: nothing came", what); return g; }
	if (recv(s, NULL, 0, MSG_PEEK | MSG_TRUNC) != 1) FAIL("%s: peek", what);
	if (recvmsg(s, &m, 0) != 1) { FAIL("%s: recvmsg: %s", what, strerror(errno)); return g; }
	for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
		if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO) { g.n4++; memcpy(&g.p4, CMSG_DATA(c), sizeof g.p4); }
		else if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_TTL) { g.nttl++; memcpy(&g.ttl, CMSG_DATA(c), sizeof(int)); }
		else if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_PKTINFO) { g.n6++; memcpy(&g.p6, CMSG_DATA(c), sizeof g.p6); }
		else FAIL("%s: a message of %d/%d", what, c->cmsg_level, c->cmsg_type);
	}
	return g;
}

static void opt(int s, int lv, int o, int v, const char *what)
{
	int r = -1;
	socklen_t l = sizeof r;
	if (setsockopt(s, lv, o, &v, sizeof v)) FAIL("set %s: %s", what, strerror(errno));
	if (getsockopt(s, lv, o, &r, &l) || r != v) FAIL("%s reads back %d, want %d", what, r, v);
}

int main(void)
{
	struct ifreq f = { .ifr_name = "lo", .ifr_flags = IFF_UP };
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(20553) };
	int s = socket(AF_INET, SOCK_DGRAM, 0), lo;
	tx = socket(AF_INET, SOCK_DGRAM, 0);
	if (ioctl(tx, SIOCSIFFLAGS, &f)) FAIL("lo up: %s", strerror(errno));
	lo = if_nametoindex("lo");
	if (bind(s, (void *)&a, sizeof a)) FAIL("bind: %s", strerror(errno));

	struct got g = take(s, "127.0.0.53", 20553, "not asked");
	if (g.n4 || g.nttl) FAIL("told without asking");
	opt(s, IPPROTO_IP, IP_PKTINFO, 1, "IP_PKTINFO");
	opt(s, IPPROTO_IP, IP_RECVTTL, 1, "IP_RECVTTL");
	static const char *const to[] = { "127.0.0.53", "127.0.0.1" };
	for (int i = 0; i < 2; i++) {
		g = take(s, to[i], 20553, to[i]);
		if (g.n4 != 1 || g.nttl != 1) { FAIL("%s: %d addresses, %d ttls", to[i], g.n4, g.nttl); continue; }
		if (g.p4.ipi_addr.s_addr != inet_addr(to[i])) FAIL("%s: address %s", to[i], inet_ntoa(g.p4.ipi_addr));
		if (g.p4.ipi_spec_dst.s_addr != inet_addr(to[i])) FAIL("%s: ours %s", to[i], inet_ntoa(g.p4.ipi_spec_dst));
		if (g.p4.ipi_ifindex != lo) FAIL("%s: interface %d, want %d", to[i], g.p4.ipi_ifindex, lo);
		if (g.ttl != 64) FAIL("%s: ttl %d", to[i], g.ttl);
	}
	opt(s, IPPROTO_IP, IP_PKTINFO, 0, "IP_PKTINFO");
	opt(s, IPPROTO_IP, IP_RECVTTL, 0, "IP_RECVTTL");
	g = take(s, "127.0.0.53", 20553, "taken back");
	if (g.n4 || g.nttl) FAIL("told after it was taken back");
	close(s);

	struct sockaddr_in6 a6 = { .sin6_family = AF_INET6, .sin6_port = htons(20554) };
	int zero = 0;
	s = socket(AF_INET6, SOCK_DGRAM, 0);
	if (s >= 0 && !setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof zero) && !bind(s, (void *)&a6, sizeof a6)) {
		struct in6_addr want;
		inet_pton(AF_INET6, "::ffff:127.0.0.53", &want);
		opt(s, IPPROTO_IPV6, IPV6_RECVPKTINFO, 1, "IPV6_RECVPKTINFO");
		opt(s, IPPROTO_IPV6, IPV6_RECVHOPLIMIT, 1, "IPV6_RECVHOPLIMIT");
		g = take(s, "127.0.0.53", 20554, "IPv6 socket");
		if (g.n6 != 1 || memcmp(&g.p6.ipi6_addr, &want, 16) || (int)g.p6.ipi6_ifindex != lo)
			FAIL("IPv6 socket: %d addresses, interface %d", g.n6, g.p6.ipi6_ifindex);
	} else printf("no IPv6: left out\n");
	if (fails) printf("FAILED %d\n", fails); else printf("OK\n");
	return fails != 0;
}
