/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The IPv4 addresses in /proc/net/{tcp,udp,route} read as Linux writes them:
 * the network-order word printed in the CPU's own order, so a reader that
 * scans the hex into a uint32_t and stores it in an in_addr gets the address
 * back on either byte order (busybox route, netstat, ss). Checks a TCP listener
 * and a UDP socket on 127.0.0.2, and the connected route of every device with
 * an address and a broadcast link. Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

/* a "HHHHHHHH:PPPP" field as an address and a port */
static int has_sock(const char *file, struct in_addr want, unsigned port)
{
	FILE *f = fopen(file, "r");
	char line[512];
	int found = 0;
	if (!f) return 0;
	if (!fgets(line, sizeof line, f)) { fclose(f); return 0; }
	while (fgets(line, sizeof line, f)) {
		unsigned sl, a, p;
		if (sscanf(line, " %u: %8X:%4X", &sl, &a, &p) != 3) continue;
		struct in_addr got = { .s_addr = a };   /* the word as the CPU reads it */
		if (got.s_addr == want.s_addr && p == port) found = 1;
	}
	fclose(f);
	return found;
}

static int sock_on(int type, const char *ip, unsigned *port)
{
	int s = socket(AF_INET, type, 0);
	struct sockaddr_in a = { .sin_family = AF_INET };
	inet_pton(AF_INET, ip, &a.sin_addr);
	socklen_t l = sizeof a;
	if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof a) != 0) return -1;
	if (type == SOCK_STREAM && listen(s, 1) != 0) return -1;
	getsockname(s, (struct sockaddr *)&a, &l);
	*port = ntohs(a.sin_port);
	return s;
}

int main(void)
{
	struct in_addr lo2;
	inet_pton(AF_INET, "127.0.0.2", &lo2);
	unsigned tp = 0, up = 0;
	int t = sock_on(SOCK_STREAM, "127.0.0.2", &tp), u = sock_on(SOCK_DGRAM, "127.0.0.2", &up);
	CHECK(t >= 0 && u >= 0, "sockets on 127.0.0.2: %s", strerror(errno));
	CHECK(has_sock("/proc/net/tcp", lo2, tp), "/proc/net/tcp has no 127.0.0.2:%u read in CPU order", tp);
	CHECK(has_sock("/proc/net/udp", lo2, up), "/proc/net/udp has no 127.0.0.2:%u read in CPU order", up);

	/* every device with an address has its connected route, read the same way */
	struct if_nameindex *ifs = if_nameindex();
	int s = socket(AF_INET, SOCK_DGRAM, 0), checked = 0;
	for (struct if_nameindex *i = ifs; i && i->if_index; i++) {
		struct ifreq r;
		memset(&r, 0, sizeof r);
		snprintf(r.ifr_name, sizeof r.ifr_name, "%s", i->if_name);
		/* point-to-point links (wireguard, tailscale) have no connected route */
		if (ioctl(s, SIOCGIFFLAGS, &r) != 0 || !(r.ifr_flags & IFF_BROADCAST)) continue;
		if (ioctl(s, SIOCGIFADDR, &r) != 0) continue;
		uint32_t ip = ((struct sockaddr_in *)&r.ifr_addr)->sin_addr.s_addr;
		if (ioctl(s, SIOCGIFNETMASK, &r) != 0) continue;
		uint32_t mask = ((struct sockaddr_in *)&r.ifr_addr)->sin_addr.s_addr;
		if ((ntohl(ip) >> 24) == 127) continue;   /* loopback has no line */
		FILE *f = fopen("/proc/net/route", "r");
		char line[256], name[32];
		unsigned dst, gw, flags, refc, use, metric, m;
		int found = 0;
		while (f && fgets(line, sizeof line, f))
			if (sscanf(line, "%31s %X %X %X %u %u %u %X", name, &dst, &gw, &flags, &refc, &use, &metric, &m) == 8 &&
			    !strcmp(name, i->if_name) && dst == (ip & mask) && m == mask && gw == 0)
				found = 1;
		if (f) fclose(f);
		char a[16];
		inet_ntop(AF_INET, &ip, a, sizeof a);
		CHECK(found, "/proc/net/route: no %s route for %s read in CPU order", i->if_name, a);
		checked++;
	}
	if_freenameindex(ifs);
	close(s); close(t); close(u);
	printf("devices %d\n", checked);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
