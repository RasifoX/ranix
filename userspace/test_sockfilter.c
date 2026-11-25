/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Classic BPF on a packet socket, as tcpdump and DHCP clients use it: the
 * program `tcpdump -dd 'udp dst port 5555'` makes, attached to an ETH_P_ALL
 * socket on lo, lets through datagrams to 5555 and not to 5556; a program
 * returning 20 keeps 20 bytes; SO_DETACH_FILTER with none attached is ENOENT
 * (libpcap's start), a jump out of the program EINVAL, SO_LOCK_FILTER makes
 * attach EPERM, SO_GET_FILTER gives the length. Runs as root. Prints FAIL
 * lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <linux/filter.h>
#include <linux/if_packet.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef SO_LOCK_FILTER
#define SO_LOCK_FILTER 44
#endif

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static struct sock_filter udp5555[] = {
	{ 0x28, 0, 0, 0x0000000c }, { 0x15, 0, 4, 0x000086dd }, { 0x30, 0, 0, 0x00000014 },
	{ 0x15, 0, 11, 0x00000011 }, { 0x28, 0, 0, 0x00000038 }, { 0x15, 8, 9, 0x000015b3 },
	{ 0x15, 0, 8, 0x00000800 }, { 0x30, 0, 0, 0x00000017 }, { 0x15, 0, 6, 0x00000011 },
	{ 0x28, 0, 0, 0x00000014 }, { 0x45, 4, 0, 0x00001fff }, { 0xb1, 0, 0, 0x0000000e },
	{ 0x48, 0, 0, 0x00000010 }, { 0x15, 0, 1, 0x000015b3 }, { 0x6, 0, 0, 0x00040000 },
	{ 0x6, 0, 0, 0x00000000 },
};

static int attach(int fd, struct sock_filter *p, unsigned short n)
{
	struct sock_fprog fp = { .len = n, .filter = p };
	return setsockopt(fd, SOL_SOCKET, SO_ATTACH_FILTER, &fp, sizeof fp) == 0 ? 0 : -errno;
}

static void send_to(unsigned short port, const char *msg)
{
	int u = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	sendto(u, msg, strlen(msg) + 1, 0, (struct sockaddr *)&to, sizeof to);
	close(u);
}

/* frames read in 300 ms: how many carried msg, and the shortest length seen */
static int count(int fd, const char *msg, int *minlen)
{
	int n = 0;
	*minlen = 1 << 30;
	for (;;) {
		struct pollfd p = { .fd = fd, .events = POLLIN };
		if (poll(&p, 1, 300) <= 0) return n;
		unsigned char b[2048];
		ssize_t r = recv(fd, b, sizeof b, 0);
		if (r <= 0) return n;
		if (r < *minlen) *minlen = (int)r;
		if (memmem(b, (size_t)r, msg, strlen(msg))) n++;
	}
}

int main(void)
{
	int fd = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
	if (fd < 0) { printf("FAIL socket: %s\nFAIL\n", strerror(errno)); return 1; }
	struct sockaddr_ll a = { .sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_ALL),
	                         .sll_ifindex = (int)if_nametoindex("lo") };
	bind(fd, (struct sockaddr *)&a, sizeof a);

	int dummy = 0;
	CHECK(setsockopt(fd, SOL_SOCKET, SO_DETACH_FILTER, NULL, 0) == -1 && errno == EINVAL,
	      "detach with no int: errno %d, want EINVAL", errno);
	CHECK(setsockopt(fd, SOL_SOCKET, SO_DETACH_FILTER, &dummy, sizeof dummy) == -1 && errno == ENOENT,
	      "detach with none: errno %d, want ENOENT", errno);
	struct sock_filter bad[] = { { 0x05, 0, 0, 5 }, { 0x6, 0, 0, 0 } };   /* ja past the end */
	CHECK(attach(fd, bad, 2) == -EINVAL, "a jump out of the program was taken");

	CHECK(attach(fd, udp5555, sizeof udp5555 / sizeof udp5555[0]) == 0, "attach udp dst port 5555");
	int ml;
	count(fd, "x", &ml);   /* empty what came before */
	send_to(5555, "to-5555");
	send_to(5556, "to-5556");
	int keep = count(fd, "to-5555", &ml);
	send_to(5556, "to-5556");
	int skip = count(fd, "to-5556", &ml);
	CHECK(keep >= 1, "datagram to 5555 filtered out (%d)", keep);
	CHECK(skip == 0, "datagram to 5556 let through %d times", skip);

	socklen_t l = 0;
	CHECK(getsockopt(fd, SOL_SOCKET, SO_GET_FILTER, NULL, &l) == 0 && l == 16,
	      "SO_GET_FILTER length %u, want 16", (unsigned)l);

	struct sock_filter twenty[] = { { 0x6, 0, 0, 20 } };
	CHECK(attach(fd, twenty, 1) == 0, "attach ret #20");
	count(fd, "x", &ml);
	send_to(5557, "a-long-enough-payload-to-cut");
	int n = count(fd, "zzz-none", &ml);
	(void)n;
	CHECK(ml == 20, "ret #20 kept %d bytes", ml);

	CHECK(setsockopt(fd, SOL_SOCKET, SO_DETACH_FILTER, &dummy, sizeof dummy) == 0, "detach");
	int one = 1;
	CHECK(setsockopt(fd, SOL_SOCKET, SO_LOCK_FILTER, &one, sizeof one) == 0, "SO_LOCK_FILTER");
	CHECK(attach(fd, twenty, 1) == -EPERM, "attach after the lock: want EPERM");
	close(fd);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
