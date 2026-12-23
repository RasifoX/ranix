/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The hop limit UDP and TCP IPv6 sockets send with. Linux: a datagram to one
 * address leaves with IPV6_UNICAST_HOPS when it is set, else with the
 * device's hop_limit (64); one to a group leaves with IPV6_MULTICAST_HOPS,
 * else 1, through the device IPV6_MULTICAST_IF names when the destination
 * has no scope id. A TCP socket's segments leave with its IPV6_UNICAST_HOPS,
 * and a connection a listener accepts has the listener's. Seen here by a
 * packet socket on the device, as tcpdump would. Run as root; on Linux in a
 * network namespace with lo up and a dummy device up. Prints FAIL lines,
 * then OK or FAIL. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

/* a packet socket that sees the packets of one device, both ways: only an
 * ETH_P_ALL one is shown what leaves, on Linux as here */
static int tap(int ifindex)
{
	int p = socket(AF_PACKET, SOCK_DGRAM, htons(ETH_P_ALL));
	if (p < 0) return -1;
	struct sockaddr_ll ll = { .sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_ALL),
	                          .sll_ifindex = ifindex };
	if (bind(p, (struct sockaddr *)&ll, sizeof ll) < 0) { close(p); return -1; }
	return p;
}

/* The hop limit of the first packet the tap sees leave with this next header and
 * destination port (in the UDP or TCP header), or -1 when none comes in 2 s. On lo
 * it is seen once more as it arrives, which may be after the next drain.
 * syn: for TCP, the flags it must have (SYN 0x02, ACK 0x10) */
static int seen_hops(int p, int nh, int dport, int syn)
{
	unsigned char b[2048];
	for (int i = 0; i < 40; i++) {
		struct pollfd pf = { p, POLLIN, 0 };
		if (poll(&pf, 1, 50) <= 0) continue;
		struct sockaddr_ll from;
		socklen_t fl = sizeof from;
		ssize_t n = recvfrom(p, b, sizeof b, 0, (struct sockaddr *)&from, &fl);
		if (from.sll_pkttype != PACKET_OUTGOING || n < 40 + 8 || from.sll_protocol != htons(ETH_P_IPV6) || (b[0] >> 4) != 6 || b[6] != nh) continue;
		if ((b[42] << 8 | b[43]) != dport) continue;
		if (nh == IPPROTO_TCP && (n < 40 + 14 || (b[40 + 13] & 0x12) != syn)) continue;
		return b[7];
	}
	return -1;
}

static void drain(int p)
{
	char b[2048];
	while (recv(p, b, sizeof b, MSG_DONTWAIT) > 0) {}
}

static int setint(int s, int opt, int v)
{
	return setsockopt(s, IPPROTO_IPV6, opt, &v, sizeof v);
}

static void udp_unicast(int lo)
{
	int p = tap(lo);
	CHECK(p >= 0, "packet socket on lo (errno %d)", errno);
	if (p < 0) return;
	int s = socket(AF_INET6, SOCK_DGRAM, 0);
	struct sockaddr_in6 a = { .sin6_family = AF_INET6, .sin6_port = htons(47101), .sin6_addr = IN6ADDR_LOOPBACK_INIT };
	drain(p);
	CHECK(sendto(s, "x", 1, 0, (struct sockaddr *)&a, sizeof a) == 1, "udp send to ::1 (errno %d)", errno);
	int h = seen_hops(p, IPPROTO_UDP, 47101, 0);
	CHECK(h == 64, "udp to ::1 leaves with the device's 64 (seen %d)", h);
	CHECK(setint(s, IPV6_UNICAST_HOPS, 9) == 0, "IPV6_UNICAST_HOPS 9");
	drain(p);
	CHECK(sendto(s, "x", 1, 0, (struct sockaddr *)&a, sizeof a) == 1, "udp send again (errno %d)", errno);
	h = seen_hops(p, IPPROTO_UDP, 47101, 0);
	CHECK(h == 9, "udp with IPV6_UNICAST_HOPS 9 leaves with 9 (seen %d)", h);
	close(s);
	close(p);
}

static void tcp_hops(int lo)
{
	int p = tap(lo);
	if (p < 0) return;
	int l = socket(AF_INET6, SOCK_STREAM, 0), one = 1;
	setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	struct sockaddr_in6 a = { .sin6_family = AF_INET6, .sin6_port = htons(47102), .sin6_addr = IN6ADDR_LOOPBACK_INIT };
	CHECK(bind(l, (struct sockaddr *)&a, sizeof a) == 0 && listen(l, 4) == 0, "tcp listen on ::1 (errno %d)", errno);
	CHECK(setint(l, IPV6_UNICAST_HOPS, 13) == 0, "listener IPV6_UNICAST_HOPS 13");
	int c = socket(AF_INET6, SOCK_STREAM, 0);
	CHECK(setint(c, IPV6_UNICAST_HOPS, 11) == 0, "client IPV6_UNICAST_HOPS 11");
	struct sockaddr_in6 me = { .sin6_family = AF_INET6, .sin6_port = htons(47103), .sin6_addr = IN6ADDR_LOOPBACK_INIT };
	setsockopt(c, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	CHECK(bind(c, (struct sockaddr *)&me, sizeof me) == 0, "client bind (errno %d)", errno);
	drain(p);
	CHECK(connect(c, (struct sockaddr *)&a, sizeof a) == 0, "tcp connect (errno %d)", errno);
	int h = seen_hops(p, IPPROTO_TCP, 47102, 0x02);
	CHECK(h == 11, "the SYN leaves with the client's 11 (seen %d)", h);
	close(p);
	p = tap(lo);
	int x = accept(l, NULL, NULL);
	CHECK(x >= 0, "accept (errno %d)", errno);
	drain(p);
	CHECK(send(x, "y", 1, 0) == 1, "send from the accepted socket (errno %d)", errno);
	h = seen_hops(p, IPPROTO_TCP, 47103, 0x10);
	CHECK(h == 13, "the accepted socket's data leaves with the listener's 13 (seen %d)", h);
	int v = 0;
	socklen_t vl = sizeof v;
	CHECK(getsockopt(x, IPPROTO_IPV6, IPV6_UNICAST_HOPS, &v, &vl) == 0 && v == 13,
	      "the accepted socket reads 13 back (%d)", v);
	close(x);
	close(c);
	close(l);
	close(p);
}

static void udp_multicast(void)
{
	int dev = 0;
	char name[IF_NAMESIZE] = "";
	struct if_nameindex *l = if_nameindex();
	for (struct if_nameindex *q = l; q && q->if_index; q++)
		if (strcmp(q->if_name, "lo")) { strcpy(name, q->if_name); dev = (int)q->if_index; break; }
	if_freenameindex(l);
	if (!dev) { printf("FAIL no device but lo\n"); fails++; return; }
	printf("multicast on %s (ifindex %d)\n", name, dev);
	int p = tap(dev);
	CHECK(p >= 0, "packet socket on %s (errno %d)", name, errno);
	if (p < 0) return;
	struct sockaddr_in6 g = { .sin6_family = AF_INET6, .sin6_port = htons(47104) };
	inet_pton(AF_INET6, "ff02::1", &g.sin6_addr);

	int s = socket(AF_INET6, SOCK_DGRAM, 0);
	CHECK(setint(s, IPV6_MULTICAST_IF, dev) == 0, "IPV6_MULTICAST_IF %d", dev);
	drain(p);
	CHECK(sendto(s, "m", 1, 0, (struct sockaddr *)&g, sizeof g) == 1, "udp send to ff02::1 (errno %d)", errno);
	int h = seen_hops(p, IPPROTO_UDP, 47104, 0);
	CHECK(h == 1, "to a group it leaves %s with 1 (seen %d)", name, h);
	CHECK(setint(s, IPV6_MULTICAST_HOPS, 5) == 0, "IPV6_MULTICAST_HOPS 5");
	drain(p);
	CHECK(sendto(s, "m", 1, 0, (struct sockaddr *)&g, sizeof g) == 1, "udp send again (errno %d)", errno);
	h = seen_hops(p, IPPROTO_UDP, 47104, 0);
	CHECK(h == 5, "with IPV6_MULTICAST_HOPS 5 it leaves %s with 5 (seen %d)", name, h);
	close(s);
	close(p);
}

int main(void)
{
	int lo = (int)if_nametoindex("lo");
	udp_unicast(lo);
	tcp_hops(lo);
	udp_multicast();
	printf(fails ? "FAIL\n" : "OK\n");
	return fails ? 1 : 0;
}
