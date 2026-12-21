/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Every packet sent to a neighbour whose link address is not known yet leaves
 * once the address comes, in order, as Linux's neighbour queue keeps them: a
 * UDP datagram larger than the MTU goes out as all of its fragments, for IPv4
 * (ARP) and IPv6 (neighbour discovery) alike. The far end is a peer outside
 * the guest on the first non-loopback interface (QEMU -netdev socket and a
 * host script) that answers the kernel's request only after the datagram was
 * sent, counts the fragments that reach it, and sends its verdict to UDP port
 * 7001. Without the peer (no verdict in 15 s) it prints "skip" and OK. The
 * interface gets 10.0.2.15/24; the peer is 10.0.2.2 and fe80::2. Root.
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#define DLEN 3000

static int set_addr(int s, const char *name, unsigned long req, uint32_t a)
{
	struct ifreq r;
	memset(&r, 0, sizeof r);
	snprintf(r.ifr_name, IFNAMSIZ, "%s", name);
	struct sockaddr_in *sin = (struct sockaddr_in *)&r.ifr_addr;
	sin->sin_family = AF_INET;
	sin->sin_addr.s_addr = htonl(a);
	return ioctl(s, req, &r);
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	if (geteuid() != 0) { puts("skip: needs root\nOK"); return 0; }
	char ifn[IFNAMSIZ] = "";
	struct if_nameindex *l = if_nameindex();
	for (struct if_nameindex *a = l; l && a->if_index && !ifn[0]; a++)
		if (strcmp(a->if_name, "lo")) snprintf(ifn, sizeof ifn, "%s", a->if_name);
	if (l) if_freenameindex(l);
	if (!ifn[0]) { puts("skip: no interface\nOK"); return 0; }
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct ifreq r;
	memset(&r, 0, sizeof r);
	snprintf(r.ifr_name, IFNAMSIZ, "%s", ifn);
	if (ioctl(s, SIOCGIFFLAGS, &r) == 0) { r.ifr_flags |= IFF_UP; ioctl(s, SIOCSIFFLAGS, &r); }
	if (set_addr(s, ifn, SIOCSIFADDR, 0x0a00020f) || set_addr(s, ifn, SIOCSIFNETMASK, 0xffffff00u)) {
		printf("FAIL address on %s: %s\nFAIL\n", ifn, strerror(errno));
		return 1;
	}
	int v = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in me = { .sin_family = AF_INET, .sin_port = htons(7001) };
	if (v < 0 || bind(v, (struct sockaddr *)&me, sizeof me)) { printf("FAIL verdict socket: %s\nFAIL\n", strerror(errno)); return 1; }
	sleep(3);   /* link-local IPv6 leaves its tentative state (Linux DAD) */
	static char data[DLEN];
	memset(data, 'q', sizeof data);
	int u = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(9), .sin_addr.s_addr = htonl(0x0a000202) };
	if (sendto(u, data, DLEN, 0, (struct sockaddr *)&to, sizeof to) != DLEN) printf("FAIL IPv4 sendto: %s\n", strerror(errno));
	sleep(2);
	int u6 = socket(AF_INET6, SOCK_DGRAM, 0);
	struct sockaddr_in6 t6 = { .sin6_family = AF_INET6, .sin6_port = htons(9), .sin6_scope_id = if_nametoindex(ifn) };
	t6.sin6_addr.s6_addr[0] = 0xfe; t6.sin6_addr.s6_addr[1] = 0x80; t6.sin6_addr.s6_addr[15] = 2;
	if (u6 < 0 || sendto(u6, data, DLEN, 0, (struct sockaddr *)&t6, sizeof t6) != DLEN) printf("FAIL IPv6 sendto: %s\n", strerror(errno));
	struct pollfd p = { v, POLLIN, 0 };
	char b[256] = {0};
	if (poll(&p, 1, 15000) <= 0 || recv(v, b, sizeof b - 1, 0) <= 0) { puts("skip: no peer answered\nOK"); return 0; }
	int n4 = -1, f4 = -1, n6 = -1, f6 = -1;
	sscanf(b, "V4 %d %d V6 %d %d", &n4, &f4, &n6, &f6);
	printf("IPv4: %d fragments reached the peer%s; IPv6: %d%s\n", n4, f4 ? ", the first among them" : ", the first missing",
	       n6, f6 ? ", the first among them" : ", the first missing");
	int fail = 0;
	if (n4 < 3 || !f4) { puts("FAIL IPv4: fragments sent before the ARP answer were lost"); fail = 1; }
	if (n6 < 3 || !f6) { puts("FAIL IPv6: fragments sent before the neighbour advertisement were lost"); fail = 1; }
	set_addr(s, ifn, SIOCSIFADDR, 0);
	puts(fail ? "FAIL" : "OK");
	return fail;
}
