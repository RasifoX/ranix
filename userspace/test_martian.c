// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* Source 0.0.0.0, as Linux (RFC 1122 3.2.1.3): a host without an address yet
 * sends from 0.0.0.0 to the limited broadcast (a DHCP DISCOVER), and that
 * must reach a UDP socket on the port (a DHCP server); the same source to a
 * unicast address is a martian and is dropped. Frames go in through an
 * AF_PACKET socket on lo, so they take the receive path a NIC's would. OK. */
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netpacket/packet.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define PORT 6767

static uint16_t csum(const void *p, int n)
{
	const uint8_t *b = p;
	uint32_t s = 0;
	for (int i = 0; i + 1 < n; i += 2) s += (uint32_t)(b[i] << 8 | b[i + 1]);
	if (n & 1) s += (uint32_t)b[n - 1] << 8;
	while (s >> 16) s = (s & 0xffff) + (s >> 16);
	return (uint16_t)~s;
}

/* Ethernet + IPv4 + UDP from src to dst:PORT, payload tag */
static int frame(uint8_t *f, uint32_t src, uint32_t dst, const char *tag)
{
	int pl = (int)strlen(tag), ul = 8 + pl, il = 20 + ul;
	memset(f, 0, 14 + il);
	memset(f, 0xff, 6);                                 /* to everyone */
	f[6] = 0x02; f[11] = 0x01;                          /* a made-up sender */
	f[12] = 0x08; f[13] = 0x00;
	uint8_t *ip = f + 14;
	ip[0] = 0x45; ip[2] = (uint8_t)(il >> 8); ip[3] = (uint8_t)il;
	ip[8] = 64; ip[9] = 17;
	uint32_t s = htonl(src), d = htonl(dst);
	memcpy(ip + 12, &s, 4); memcpy(ip + 16, &d, 4);
	uint16_t c = csum(ip, 20);
	ip[10] = (uint8_t)(c >> 8); ip[11] = (uint8_t)c;
	uint8_t *u = ip + 20;
	u[0] = 0x00; u[1] = 68; u[2] = PORT >> 8; u[3] = PORT & 0xff;
	u[4] = (uint8_t)(ul >> 8); u[5] = (uint8_t)ul;      /* checksum 0: none */
	memcpy(u + 8, tag, pl);
	return 14 + il;
}

static int got(int u, const char *tag)
{
	struct pollfd p = { .fd = u, .events = POLLIN };
	char b[64];
	while (poll(&p, 1, 500) > 0) {
		ssize_t n = recv(u, b, sizeof b - 1, 0);
		if (n < 0) return 0;
		b[n] = 0;
		if (!strcmp(b, tag)) return 1;
	}
	return 0;
}

int main(void)
{
	int u = socket(AF_INET, SOCK_DGRAM, 0), one = 1;
	setsockopt(u, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(PORT) };
	if (u < 0 || bind(u, (struct sockaddr *)&a, sizeof a)) { printf("FAIL bind: %s\n", strerror(errno)); return 1; }
	int pk = socket(AF_PACKET, SOCK_RAW, 0);
	if (pk < 0) { printf("FAIL AF_PACKET: %s\n", strerror(errno)); return 1; }
	struct sockaddr_ll ll = { .sll_family = AF_PACKET, .sll_ifindex = (int)if_nametoindex("lo"), .sll_halen = 6 };
	memset(ll.sll_addr, 0xff, 6);
	uint8_t f[128];
	int bad = 0, n;

	n = frame(f, 0, 0xffffffff, "discover");
	if (sendto(pk, f, n, 0, (struct sockaddr *)&ll, sizeof ll) != n) { printf("FAIL send: %s\n", strerror(errno)); return 1; }
	if (!got(u, "discover")) { puts("FAIL 0.0.0.0 -> 255.255.255.255 did not reach the socket"); bad = 1; }

	n = frame(f, 0, 0x7f000001, "martian");
	if (sendto(pk, f, n, 0, (struct sockaddr *)&ll, sizeof ll) != n) { printf("FAIL send: %s\n", strerror(errno)); return 1; }
	if (got(u, "martian")) { puts("FAIL 0.0.0.0 -> 127.0.0.1 was taken"); bad = 1; }

	if (bad) return 1;
	puts("OK");
	return 0;
}
