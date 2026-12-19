/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Many listeners for one packet. On Linux every AF_PACKET socket that asks
 * for a frame's type gets its own copy, and every raw ICMP socket gets each
 * ICMP message that arrives (an echo reply included), however many such
 * sockets there are: the kernel walks its lists of them, there is no count
 * past which the rest are skipped. Several tcpdump, dhcp and ping tools at
 * once then all see the traffic. Here 40 of each, in a new network namespace
 * on lo. Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/ip_icmp.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#define NSOCK 40

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static const char mark[] = "tapmany-7f3c";

static int lo_up(void)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct ifreq r;
	memset(&r, 0, sizeof r);
	strcpy(r.ifr_name, "lo");
	if (s < 0 || ioctl(s, SIOCGIFFLAGS, &r)) return -1;
	r.ifr_flags |= IFF_UP;
	int e = ioctl(s, SIOCSIFFLAGS, &r);
	close(s);
	return e;
}

/* does the socket hold a datagram containing needle (non-blocking reads) */
static int saw(int fd, const void *needle, size_t nlen, int (*want)(const unsigned char *, ssize_t))
{
	unsigned char b[2048];
	for (int i = 0; i < 16; i++) {
		ssize_t n = recv(fd, b, sizeof b, MSG_DONTWAIT);
		if (n < 0) return 0;
		if (want ? want(b, n) : memmem(b, (size_t)n, needle, nlen) != NULL) return 1;
	}
	return 0;
}

static unsigned short echo_ident = 0x4d2b;

/* an ICMP echo reply with our identifier, after the IP header raw sockets read */
static int is_reply(const unsigned char *b, ssize_t n)
{
	if (n < 20) return 0;
	int ihl = (b[0] & 15) * 4;
	if (n < ihl + 8) return 0;
	const struct icmphdr *h = (const void *)(b + ihl);
	return h->type == ICMP_ECHOREPLY && h->un.echo.id == htons(echo_ident);
}

static unsigned short csum(const void *p, size_t n)
{
	const unsigned short *w = p;
	unsigned long s = 0;
	for (; n > 1; n -= 2) s += *w++;
	if (n) s += *(const unsigned char *)w;
	while (s >> 16) s = (s & 0xffff) + (s >> 16);
	return (unsigned short)~s;
}

int main(void)
{
	if (unshare(CLONE_NEWNET)) { printf("FAIL unshare(CLONE_NEWNET): %s\n", strerror(errno)); return 1; }
	if (lo_up()) { printf("FAIL lo up: %s\n", strerror(errno)); return 1; }

	int pk[NSOCK], ic[NSOCK];
	for (int i = 0; i < NSOCK; i++) {
		pk[i] = socket(AF_PACKET, SOCK_DGRAM, htons(ETH_P_ALL));
		ic[i] = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
		if (pk[i] < 0 || ic[i] < 0) { printf("FAIL socket %d: %s\n", i, strerror(errno)); return 1; }
	}

	struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(9), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	int u = socket(AF_INET, SOCK_DGRAM, 0);
	CHECK(sendto(u, mark, sizeof mark, 0, (struct sockaddr *)&to, sizeof to) == (ssize_t)sizeof mark, "udp send");
	usleep(100000);
	int got = 0;
	for (int i = 0; i < NSOCK; i++) got += saw(pk[i], mark, sizeof mark, NULL);
	CHECK(got == NSOCK, "%d of %d packet sockets saw the datagram", got, NSOCK);

	struct icmphdr e;
	memset(&e, 0, sizeof e);
	e.type = ICMP_ECHO;
	e.un.echo.id = htons(echo_ident);
	e.un.echo.sequence = htons(1);
	e.checksum = csum(&e, sizeof e);
	CHECK(sendto(ic[0], &e, sizeof e, 0, (struct sockaddr *)&to, sizeof to) == (ssize_t)sizeof e, "icmp send");
	usleep(100000);
	got = 0;
	for (int i = 0; i < NSOCK; i++) got += saw(ic[i], NULL, 0, is_reply);
	CHECK(got == NSOCK, "%d of %d raw ICMP sockets saw the echo reply", got, NSOCK);

	printf(fails ? "FAIL\n" : "OK\n");
	return fails ? 1 : 0;
}
