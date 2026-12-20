/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* test_udp6pktinfo: a UDP over IPv6 socket that asked with IPV6_RECVPKTINFO
 * and IPV6_RECVHOPLIMIT gets IPV6_PKTINFO (the destination address and the
 * interface it came in on) and IPV6_HOPLIMIT with every datagram (RFC 3542 6),
 * as on Linux. avahi-daemon asserts it gets IPV6_PKTINFO on every mDNS
 * datagram and aborted when Ranix gave none on UDP (raw ICMPv6 had it).
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int fails;
static void check(const char *what, int ok)
{
	if (!ok) { printf("FAIL %s (errno %d)\n", what, errno); fails++; }
}

int main(void)
{
	int r = socket(AF_INET6, SOCK_DGRAM, 0), w = socket(AF_INET6, SOCK_DGRAM, 0);
	check("sockets", r >= 0 && w >= 0);
	struct sockaddr_in6 a = { .sin6_family = AF_INET6, .sin6_addr = IN6ADDR_LOOPBACK_INIT };
	check("bind", bind(r, (struct sockaddr *)&a, sizeof a) == 0);
	socklen_t al = sizeof a;
	check("getsockname", getsockname(r, (struct sockaddr *)&a, &al) == 0);
	int one = 1;
	check("RECVPKTINFO", setsockopt(r, IPPROTO_IPV6, IPV6_RECVPKTINFO, &one, sizeof one) == 0);
	check("RECVHOPLIMIT", setsockopt(r, IPPROTO_IPV6, IPV6_RECVHOPLIMIT, &one, sizeof one) == 0);
	int hops = 7;
	check("UNICAST_HOPS", setsockopt(w, IPPROTO_IPV6, IPV6_UNICAST_HOPS, &hops, sizeof hops) == 0);
	check("sendto", sendto(w, "mdns", 4, 0, (struct sockaddr *)&a, sizeof a) == 4);

	char buf[16], ctl[256];
	struct iovec iov = { buf, sizeof buf };
	struct sockaddr_in6 from;
	struct msghdr m = { .msg_name = &from, .msg_namelen = sizeof from, .msg_iov = &iov, .msg_iovlen = 1,
			    .msg_control = ctl, .msg_controllen = sizeof ctl };
	check("recvmsg", recvmsg(r, &m, 0) == 4);

	int got_pi = 0, got_hl = 0;
	for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
		if (c->cmsg_level != IPPROTO_IPV6) continue;
		if (c->cmsg_type == IPV6_PKTINFO) {
			struct in6_pktinfo pi;
			memcpy(&pi, CMSG_DATA(c), sizeof pi);
			got_pi = 1;
			check("pktinfo addr ::1", IN6_IS_ADDR_LOOPBACK(&pi.ipi6_addr));
			check("pktinfo ifindex lo", pi.ipi6_ifindex == (int)if_nametoindex("lo"));
		} else if (c->cmsg_type == IPV6_HOPLIMIT) {
			int h;
			memcpy(&h, CMSG_DATA(c), sizeof h);
			got_hl = 1;
			check("hoplimit 7", h == 7);
		}
	}
	check("IPV6_PKTINFO given", got_pi);
	check("IPV6_HOPLIMIT given", got_hl);
	close(r); close(w);
	if (fails) return 1;
	printf("OK\n");
	return 0;
}
