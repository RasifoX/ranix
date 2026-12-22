/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* An accepted TCP connection has the options its listener had; with SO_REUSEADDR
 * among them, a server's port can be bound again while its connections are open. */
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

static const struct { int level, opt, val; const char *name; } opts[] = {
	{ SOL_SOCKET, SO_REUSEADDR, 1, "reuseaddr" }, { SOL_SOCKET, SO_REUSEPORT, 1, "reuseport" },
	{ SOL_SOCKET, SO_KEEPALIVE, 1, "keepalive" }, { SOL_SOCKET, SO_OOBINLINE, 1, "oobinline" },
	{ SOL_SOCKET, SO_RCVBUF, 40000, "rcvbuf" },
	{ SOL_SOCKET, SO_SNDBUF, 50000, "sndbuf" },   { IPPROTO_TCP, TCP_NODELAY, 1, "nodelay" },
};
#define N (sizeof opts / sizeof opts[0])

int main(void)
{
	int fails = 0, l = socket(AF_INET, SOCK_STREAM, 0), c = socket(AF_INET, SOCK_STREAM, 0), s, l2, one = 1;
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t n = sizeof a;
	struct linger lg = { 1, 7 }, lg2 = { 0, 0 };
	struct timeval tv = { 9, 0 }, tv2 = { 0, 0 };
	for (unsigned i = 0; i < N; i++) setsockopt(l, opts[i].level, opts[i].opt, &opts[i].val, sizeof(int));
	setsockopt(l, SOL_SOCKET, SO_LINGER, &lg, sizeof lg);
	setsockopt(l, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	if (bind(l, (struct sockaddr *)&a, n) || listen(l, 4) || getsockname(l, (struct sockaddr *)&a, &n) ||
	    connect(c, (struct sockaddr *)&a, n) || (s = accept(l, 0, 0)) < 0) { perror("setup"); return 1; }
	for (unsigned i = 0; i < N; i++) {
		int x = -1, y = -2;
		socklen_t k = sizeof x;
		getsockopt(l, opts[i].level, opts[i].opt, &x, &k);
		getsockopt(s, opts[i].level, opts[i].opt, &y, &k);
		printf("acceptopts-%s: %s (%d, %d)\n", opts[i].name, x == y ? "ok" : "FAIL", x, y);
		fails += x != y;
	}
	int prio = 3, sprio = -1;
	n = sizeof prio;
	setsockopt(l, SOL_SOCKET, SO_PRIORITY, &prio, n);
	int c2 = socket(AF_INET, SOCK_STREAM, 0), s2 = connect(c2, (struct sockaddr *)&a, sizeof a) ? -1 : accept(l, 0, 0);
	getsockopt(s2, SOL_SOCKET, SO_PRIORITY, &sprio, &n);
	printf("acceptopts-priority-not: %s (%d)\n", sprio == 0 ? "ok" : "FAIL", sprio);
	fails += sprio != 0;
	n = sizeof lg2;
	getsockopt(s, SOL_SOCKET, SO_LINGER, &lg2, &n);
	n = sizeof tv2;
	getsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv2, &n);
	int same = lg2.l_onoff && lg2.l_linger == 7 && tv2.tv_sec == 9;
	printf("acceptopts-linger-timeout: %s\n", same ? "ok" : "FAIL");
	fails += !same;

	close(l);
	l2 = socket(AF_INET, SOCK_STREAM, 0);
	setsockopt(l2, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	int again = bind(l2, (struct sockaddr *)&a, sizeof a) == 0 && listen(l2, 4) == 0;
	printf("acceptopts-server-again: %s\n", again ? "ok" : "FAIL");
	fails += !again;
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
