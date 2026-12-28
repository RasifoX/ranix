/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The address recvfrom gives is the sender's, all of it:
 *  - an IPv4 datagram at an IPv6 socket comes from ::ffff:a.b.c.d (RFC 3493,
 *    3.7) and the sender's port, also after IPv6 datagrams passed;
 *  - a ping socket's echo reply comes from the host that answered, port 0
 *    (ICMP has none), also with MSG_PEEK and through a raw ICMP socket.
 * Prints OK, or FAIL lines (SKIP for ping sockets where they are not allowed). */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/ip_icmp.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { int e_ = errno; printf("FAIL "); printf(__VA_ARGS__); printf(" (errno %d)\n", e_); fflush(stdout); fails++; } } while (0)

static void lo_up(void)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct ifreq r;
	memset(&r, 0, sizeof r);
	strcpy(r.ifr_name, "lo");
	if (ioctl(s, SIOCGIFFLAGS, &r) == 0 && !(r.ifr_flags & IFF_UP)) {
		r.ifr_flags |= IFF_UP;
		ioctl(s, SIOCSIFFLAGS, &r);
	}
	close(s);
}

static ssize_t get(int s, int flags, void *a, socklen_t *l)
{
	char b[256];
	struct pollfd p = { s, POLLIN, 0 };
	if (poll(&p, 1, 2000) != 1) return -1;
	return recvfrom(s, b, sizeof b, flags, a, l);
}

/* memory that queued packets may use again holds other addresses */
static void stir(int port6, int i)
{
	int s = socket(AF_INET6, SOCK_DGRAM, 0);
	struct sockaddr_in6 to = { .sin6_family = AF_INET6, .sin6_port = htons(port6), .sin6_addr = in6addr_loopback };
	for (int k = 0; k <= i % 4; k++) (void)!sendto(s, "stir", 4, 0, (void *)&to, sizeof to);
	close(s);
}

static void v4_at_v6(void)
{
	int r = socket(AF_INET6, SOCK_DGRAM, 0), s = socket(AF_INET, SOCK_DGRAM, 0);
	int off = 0;
	setsockopt(r, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof off);
	struct sockaddr_in6 a6 = { .sin6_family = AF_INET6, .sin6_addr = in6addr_any }, from;
	socklen_t l = sizeof a6;
	CHECK(bind(r, (void *)&a6, sizeof a6) == 0 && getsockname(r, (void *)&a6, &l) == 0, "bind ::");
	struct sockaddr_in me = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) }, to = me;
	l = sizeof me;
	CHECK(bind(s, (void *)&me, sizeof me) == 0 && getsockname(s, (void *)&me, &l) == 0, "bind 127.0.0.1");
	to.sin_port = a6.sin6_port;
	struct in6_addr want;
	inet_pton(AF_INET6, "::ffff:127.0.0.1", &want);
	for (int i = 0; i < 200 && !fails; i++) {
		stir(ntohs(a6.sin6_port), i);
		for (int k = 0; k <= i % 4; k++) { l = sizeof from; get(r, 0, &from, &l); }
		CHECK(sendto(s, "x", 1, 0, (void *)&to, sizeof to) == 1, "sendto IPv4");
		for (int peek = 1; peek >= 0; peek--) {
			memset(&from, 0x55, sizeof from);
			l = sizeof from;
			CHECK(get(r, peek ? MSG_PEEK : 0, &from, &l) == 1, "recvfrom at ::");
			char t[64] = "?";
			inet_ntop(AF_INET6, &from.sin6_addr, t, sizeof t);
			CHECK(l == sizeof from && from.sin6_family == AF_INET6 && !memcmp(&from.sin6_addr, &want, 16) &&
			      from.sin6_port == me.sin_port, "IPv4 at ::, round %d: from %s port %u", i, t, ntohs(from.sin6_port));
		}
	}
	close(r); close(s);
}

static void echo(int type)
{
	int fd = open("/proc/sys/net/ipv4/ping_group_range", O_WRONLY);
	if (fd >= 0) { (void)!write(fd, "0 2147483647", 12); close(fd); }
	int s = socket(AF_INET, type, IPPROTO_ICMP);
	if (s < 0) { printf("SKIP ICMP socket type %d (errno %d)\n", type, errno); return; }
	struct sockaddr_in to = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) }, from;
	for (int i = 0; i < 200 && !fails; i++) {
		char pkt[64] = { 0 };
		struct icmphdr h = { .type = ICMP_ECHO, .un.echo = { htons(77), htons(i) } };
		memcpy(pkt, &h, sizeof h);
		uint32_t sum = 0;
		for (unsigned k = 0; k < sizeof pkt; k += 2) { uint16_t w; memcpy(&w, pkt + k, 2); sum += w; }
		sum = (sum & 0xffff) + (sum >> 16);
		h.checksum = (uint16_t)~(sum + (sum >> 16));
		memcpy(pkt, &h, sizeof h);
		stir(9, i);
		CHECK(sendto(s, pkt, sizeof pkt, 0, (void *)&to, sizeof to) == sizeof pkt, "echo request");
		for (int peek = 1; peek >= 0; peek--) {
			memset(&from, 0x55, sizeof from);
			socklen_t l = sizeof from;
			CHECK(get(s, peek ? MSG_PEEK : 0, &from, &l) > 0, "echo reply");
			CHECK(l == sizeof from && from.sin_family == AF_INET && from.sin_addr.s_addr == to.sin_addr.s_addr &&
			      from.sin_port == 0, "echo, socket type %d, round %d: from %s port %u", type, i,
			      inet_ntoa(from.sin_addr), ntohs(from.sin_port));
		}
		/* a raw socket sees the request too where lo hands it one */
		while (recv(s, pkt, sizeof pkt, MSG_DONTWAIT) > 0) {}
	}
	close(s);
}

int main(void)
{
	lo_up();
	v4_at_v6();
	echo(SOCK_DGRAM);
	echo(SOCK_RAW);
	if (!fails) printf("OK\n");
	return fails != 0;
}
