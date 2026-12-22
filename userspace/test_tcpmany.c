/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What a segment costs must not grow with the connections closed a moment ago or
 * held open: a web server leaves thousands. And a socket is found by the ports it
 * has now: after bind, listen, connect, and a connect undone and made again. */
#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define CLOSED 3000
#define HELD   400

static int fails;
static void ok(int c, const char *what) { printf("tcpmany-%s: %s\n", what, c ? "ok" : "FAIL"); fails += !c; }

static struct sockaddr_in at(int port)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	return a;
}

static int port_of(int fd)
{
	struct sockaddr_in a; socklen_t n = sizeof a;
	return getsockname(fd, (struct sockaddr *)&a, &n) ? -1 : ntohs(a.sin_port);
}

static int listener(int port)
{
	int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
	struct sockaddr_in a = at(port);
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	if (bind(fd, (struct sockaddr *)&a, sizeof a) || listen(fd, 64)) { close(fd); return -1; }
	return fd;
}

/* a connection to l: both ends */
static int pair(int l, int *srv)
{
	struct sockaddr_in a = at(port_of(l));
	int c = socket(AF_INET, SOCK_STREAM, 0);
	if (connect(c, (struct sockaddr *)&a, sizeof a) || (*srv = accept(l, 0, 0)) < 0) { close(c); return -1; }
	return c;
}

static int echo(int a, int b, char x)
{
	char y = 0, z = 0;
	return write(a, &x, 1) == 1 && read(b, &y, 1) == 1 && write(b, &y, 1) == 1 && read(a, &z, 1) == 1 && z == x;
}

/* the quickest of some connections opened and closed, in ns: what is left without
 * the scheduler's noise; -1 if one failed */
static long best(int l, int n)
{
	long m = 1L << 40;
	while (n-- > 0) {
		struct timespec b, e;
		int s;
		clock_gettime(CLOCK_MONOTONIC, &b);
		int c = pair(l, &s);
		if (c < 0) return -1;
		clock_gettime(CLOCK_MONOTONIC, &e);
		close(c); close(s);
		long t = (e.tv_sec - b.tv_sec) * 1000000000L + e.tv_nsec - b.tv_nsec;
		if (t < m) m = t;
	}
	return m;
}

int main(void)
{
	static int held[HELD][2];
	struct rlimit r = { 1024, 4096 };
	setrlimit(RLIMIT_NOFILE, &r);
	int l = listener(0), s, c = pair(l, &s), good = 1;
	ok(c >= 0 && echo(c, s, 'a'), "connect");
	long before = best(l, 50);
	for (int i = 0; i < HELD && good; i++) good = (held[i][0] = pair(l, &held[i][1])) >= 0;
	ok(good, "open");
	good = best(l, CLOSED) > 0;
	long after = best(l, 200);
	printf("a connection %ld ns at first, %ld ns with %d open and %d just closed\n", before, after, HELD, CLOSED);
	ok(before > 0 && after > 0 && after < 2 * before, "cost");
	for (int i = 0; i < HELD && good; i++) good = echo(held[i][0], held[i][1], (char)i);
	ok(good, "each-finds-its-own");

	int d = pair(l, &s);
	struct sockaddr_in a, un = { .sin_family = AF_UNSPEC };
	/* the same socket undone and connected elsewhere */
	int l3 = listener(0);
	a = at(port_of(l3));
	ok(connect(d, (struct sockaddr *)&un, sizeof un) == 0 && connect(d, (struct sockaddr *)&a, sizeof a) == 0 &&
	   (s = accept(l3, 0, 0)) >= 0 && echo(d, s, 'c'), "connect-again");
	close(l3);
	int e = socket(AF_INET, SOCK_STREAM, 0);
	ok(connect(e, (struct sockaddr *)&a, sizeof a) == -1 && errno == ECONNREFUSED, "closed-refuses");
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
