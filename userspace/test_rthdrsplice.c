// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* An IPv6 UDP socket with a 640-byte type 4 routing header, an MTU of 1280 and
 * UDP_CORK, fed by splice from a pipe, then by tee of another pipe's page:
 * LTP setsockopt11's steps (CVE-2026-53362, Linux 736b380e28d0) without its
 * memory pollution. The kernel stays up and the teed page keeps its bytes.
 * Ranix reset the machine on it (Casper, unprivileged). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef UDP_CORK
#define UDP_CORK 1
#endif

int main(void)
{
	for (int it = 0; it < 64; it++) {
		int p0[2], p1[2];
		if (pipe(p0) || pipe(p1)) { puts("FAIL pipe"); return 1; }
		fcntl(p0[1], F_SETPIPE_SZ, 1 << 20);
		fcntl(p1[1], F_SETPIPE_SZ, 1 << 20);
		char pat[256];
		memset(pat, 0x42, sizeof pat);
		if (write(p0[1], pat, sizeof pat) != (ssize_t)sizeof pat) { puts("FAIL write"); return 1; }
		int s = socket(AF_INET6, SOCK_DGRAM, 0);
		if (s < 0) { printf("FAIL socket: %s\n", strerror(errno)); return 1; }
		unsigned char b[640];
		memset(b, 0, sizeof b);
		b[1] = 79; b[2] = 4; b[3] = 38; b[4] = 38;
		for (int i = 0; i < 39; i++) memcpy(b + 8 + 16 * i, &in6addr_loopback, 16);
		b[633] = 6;
		if (setsockopt(s, IPPROTO_IPV6, IPV6_RTHDR, b, sizeof b)) {
			if (errno == EINVAL) { puts("OK"); return 0; }   /* type 4 not taken: nothing to reach */
			printf("FAIL IPV6_RTHDR: %s\n", strerror(errno)); return 1;
		}
		int mtu = 1280, one = 1;
		setsockopt(s, IPPROTO_IPV6, IPV6_MTU, &mtu, sizeof mtu);
		struct sockaddr_in6 a = { .sin6_family = AF_INET6, .sin6_port = htons(12345), .sin6_addr = in6addr_loopback };
		if (connect(s, (struct sockaddr *)&a, sizeof a)) { printf("FAIL connect: %s\n", strerror(errno)); return 1; }
		setsockopt(s, IPPROTO_UDP, UDP_CORK, &one, sizeof one);
		char w[592];
		memset(w, 0, sizeof w);
		w[586] = 1;
		if (write(p1[1], w, sizeof w) != (ssize_t)sizeof w) { puts("FAIL write"); return 1; }
		splice(p1[0], NULL, s, NULL, sizeof w, SPLICE_F_MORE);
		tee(p0[0], p1[1], 256, 0);
		splice(p1[0], NULL, s, NULL, 256, SPLICE_F_MORE);
		close(s);
		char rb[256];
		if (read(p0[0], rb, sizeof rb) != (ssize_t)sizeof rb) { puts("FAIL read back"); return 1; }
		for (int i = 0; i < 256; i++)
			if ((unsigned char)rb[i] != 0x42) { printf("FAIL the teed page changed at %d (round %d)\n", i, it); return 1; }
		close(p0[0]); close(p0[1]); close(p1[0]); close(p1[1]);
	}
	puts("OK");
	return 0;
}
