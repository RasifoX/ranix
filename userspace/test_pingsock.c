/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Ping sockets (socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP)) as Linux has them:
 * the kernel puts the socket's own identifier in every echo request it sends
 * (its "port", which getsockname shows), and an echo reply goes to the socket
 * whose identifier it carries, not to whichever ICMP socket was opened first.
 * Two sockets ping 127.0.0.1 at once; each must get its own reply. QEMU's user
 * network (libslirp) answers a guest's ping through such a socket, so with
 * another one open on the host the guest's pings went nowhere.
 * Prints OK or FAIL lines (SKIP where ping sockets are not allowed). */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/ip_icmp.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int failed;

static int send_echo(int s, uint16_t id, uint16_t seq)
{
	struct icmphdr h;
	char pkt[sizeof h + 8];
	memset(&h, 0, sizeof h);
	h.type = ICMP_ECHO;
	h.un.echo.id = htons(id);   /* the kernel replaces it */
	h.un.echo.sequence = htons(seq);
	memcpy(pkt, &h, sizeof h);
	memcpy(pkt + sizeof h, "ranixpng", 8);
	struct sockaddr_in to = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	return sendto(s, pkt, sizeof pkt, 0, (struct sockaddr *)&to, sizeof to) == (ssize_t)sizeof pkt ? 0 : -1;
}

/* the socket's identifier: its port */
static uint16_t ident(int s)
{
	struct sockaddr_in a;
	socklen_t l = sizeof a;
	memset(&a, 0, sizeof a);
	if (getsockname(s, (struct sockaddr *)&a, &l)) return 0;
	return ntohs(a.sin_port);
}

static void expect_reply(const char *name, int s, uint16_t seq)
{
	struct pollfd p = { s, POLLIN, 0 };
	char buf[256];
	if (poll(&p, 1, 2000) != 1) { printf("FAIL: %s: no echo reply in 2 s\n", name); failed = 1; return; }
	ssize_t n = recv(s, buf, sizeof buf, 0);
	struct icmphdr h;
	if (n < (ssize_t)sizeof h) { printf("FAIL: %s: short reply %zd\n", name, n); failed = 1; return; }
	memcpy(&h, buf, sizeof h);
	if (h.type != ICMP_ECHOREPLY || ntohs(h.un.echo.id) != ident(s) || ntohs(h.un.echo.sequence) != seq ||
	    n != (ssize_t)sizeof h + 8 || memcmp(buf + sizeof h, "ranixpng", 8)) {
		printf("FAIL: %s: reply type %u id %u (own %u) seq %u len %zd\n", name, h.type,
		       ntohs(h.un.echo.id), ident(s), ntohs(h.un.echo.sequence), n);
		failed = 1;
	}
}

int main(void)
{
	int a = socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP);
	if (a < 0 && (errno == EACCES || errno == EPERM)) { printf("SKIP\n"); return 0; }
	int b = socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP);
	if (a < 0 || b < 0) { printf("FAIL: socket: %s\n", strerror(errno)); return 1; }
	/* b first: a reply must not go to the socket that happens to come first */
	if (send_echo(b, 0x2222, 7) || send_echo(a, 0x1111, 5)) { printf("FAIL: sendto: %s\n", strerror(errno)); return 1; }
	if (!ident(a) || !ident(b) || ident(a) == ident(b)) {
		printf("FAIL: identifiers %u and %u, want two different ones\n", ident(a), ident(b));
		failed = 1;
	}
	expect_reply("first socket", a, 5);
	expect_reply("second socket", b, 7);
	struct pollfd p = { a, POLLIN, 0 };
	if (poll(&p, 1, 200) == 1) { printf("FAIL: first socket got a second reply (the other's)\n"); failed = 1; }
	printf(failed ? "FAIL\n" : "OK\n");
	return failed;
}
