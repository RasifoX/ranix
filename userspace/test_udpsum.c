/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * Every UDP datagram that leaves by a card carries a checksum (RFC 1122 4.1.3.4),
 * so that its receiver can tell what was damaged on the way. Ranix sent those of
 * IPv4 without one. Needs a card with an address and CAP_NET_RAW: datagrams go
 * to the discard port of the card's gateway (without one to everybody on the
 * link), and a packet socket shows how they leave, those in fragments too. Where
 * a card completes the checksum itself the frame still has the pseudo header's
 * sum in it, which is as good.
 * FAIL lines, then OK or FAIL. */
#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static uint32_t add(uint32_t s, const uint8_t *p, size_t n)
{
	for (size_t i = 0; i < n; i++) s += i & 1 ? p[i] : (uint32_t)p[i] << 8;
	while (s >> 16) s = (s & 0xffff) + (s >> 16);
	return s;
}

/* The datagram of n bytes to port as it leaves, put together in d (its UDP header
 * first): its checksum is right, or is left open for the card. */
static int look(int ps, int port, int n)
{
	static uint8_t d[70000];
	uint8_t f[2048], ph[12];
	int got = 0, all = -1, id = -1;
	while (all < 0 || got < all) {
		struct pollfd p = { ps, POLLIN, 0 };
		if (poll(&p, 1, 2000) != 1) { printf("FAIL %d bytes: seen %d of them leave\n", n, got); return 1; }
		ssize_t r = recv(ps, f, sizeof f, 0);
		if (r < 35 || f[12] != 8 || f[13] || (f[14] >> 4) != 4 || f[23] != 17) continue;
		int h = (f[14] & 15) * 4, off = ((f[20] & 0x1f) << 8 | f[21]) * 8, len = (f[16] << 8 | f[17]) - h, more = f[20] & 0x20;
		if (!off) {
			if ((f[14 + h + 2] << 8 | f[14 + h + 3]) != port) continue;
			id = f[18] << 8 | f[19];
			memcpy(ph, f + 26, 8);
		} else if ((f[18] << 8 | f[19]) != id) continue;
		if (off + len > (int)sizeof d || 14 + h + len > r) continue;
		memcpy(d + off, f + 14 + h, (size_t)len);
		got += len;
		if (!more) all = off + len;
	}
	uint32_t has = (uint32_t)d[6] << 8 | d[7];
	ph[8] = 0; ph[9] = 17; ph[10] = (uint8_t)(all >> 8); ph[11] = (uint8_t)all;
	uint32_t pseudo = add(0, ph, 12), sum = add(pseudo, d, (size_t)all);
	if (all != n + 8) { printf("FAIL %d bytes: %d left\n", n, all - 8); return 1; }
	if (!has) { printf("FAIL %d bytes left without a checksum\n", n); return 1; }
	if (sum != 0xffff && has != pseudo) { printf("FAIL %d bytes left with a wrong checksum %04x\n", n, has); return 1; }
	return 0;
}

/* The gateway of card name, 0 when it has none. */
static uint32_t gateway(const char *name)
{
	char line[256], card[64];
	unsigned dst, gw, flags, found = 0;
	FILE *f = fopen("/proc/net/route", "r");
	while (f && fgets(line, sizeof line, f))
		if (sscanf(line, "%63s %x %x %x", card, &dst, &gw, &flags) == 4 && !strcmp(card, name) && !dst && gw) found = gw;
	if (f) fclose(f);
	return found;
}

int main(void)
{
	static const int size[] = { 1, 0, 2, 7, 64, 1471, 1472, 1473, 4001, 30000 };
	static uint8_t data[30000];
	struct ifaddrs *all, *i;
	int bad = 0, on = 1;
	if (getifaddrs(&all)) { printf("FAIL getifaddrs: %s\nFAIL\n", strerror(errno)); return 1; }
	for (i = all; i; i = i->ifa_next)
		if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET && i->ifa_flags & IFF_UP && i->ifa_flags & IFF_BROADCAST && !(i->ifa_flags & IFF_LOOPBACK)) break;
	if (!i) { puts("FAIL no card with an address\nFAIL"); return 1; }
	uint32_t ip = ((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr, mask = ((struct sockaddr_in *)i->ifa_netmask)->sin_addr.s_addr;
	struct sockaddr_ll ll = { .sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_ALL), .sll_ifindex = (int)if_nametoindex(i->ifa_name) };
	struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(9), .sin_addr.s_addr = gateway(i->ifa_name) };
	if (!to.sin_addr.s_addr) to.sin_addr.s_addr = ip | ~mask;
	int ps = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL)), s = socket(AF_INET, SOCK_DGRAM, 0);
	if (ps < 0 || s < 0 || bind(ps, (void *)&ll, sizeof ll) || setsockopt(s, SOL_SOCKET, SO_BROADCAST, &on, sizeof on)) {
		printf("FAIL setup: %s\nFAIL\n", strerror(errno));
		return 1;
	}
	for (size_t k = 0; k < sizeof data; k++) data[k] = (uint8_t)(k * 7 + k / 251);
	for (size_t k = 0; k < sizeof size / sizeof *size; k++) {
		if (sendto(s, data, (size_t)size[k], 0, (void *)&to, sizeof to) != size[k]) { printf("FAIL sendto of %d: %s\n", size[k], strerror(errno)); bad = 1; continue; }
		bad |= look(ps, ntohs(to.sin_port), size[k]);
	}
	puts(bad ? "FAIL" : "OK");
	return bad;
}
