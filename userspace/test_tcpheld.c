/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Bytes a send took and held back (MSG_MORE, TCP_CORK) are never lost: not when the next
 * send finds the peer's window shut and says EAGAIN, and not when the socket is closed
 * while it is shut. The reader sleeps first, so the window does shut; then every byte
 * the sends took must come, in order, and nothing else. */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define ROUNDS 24
static unsigned seed;
static unsigned rnd(unsigned n) { seed = seed * 1103515245u + 12345u; return (seed >> 8) % n; }
static unsigned char at(unsigned long i) { return (unsigned char)(i * 31 + (i >> 8) * 7 + (i >> 16)); }

struct reader { int fd, sleep_ms; unsigned long got, wrong_at; int wrong, err; };

static void *reader(void *p)
{
	struct reader *r = p;
	unsigned char b[7000];
	ssize_t n;
	usleep(r->sleep_ms * 1000);
	while ((n = read(r->fd, b, sizeof b)) > 0)
		for (ssize_t i = 0; i < n; i++, r->got++)
			if (b[i] != at(r->got) && !r->wrong) { r->wrong = 1; r->wrong_at = r->got; }
	if (n < 0) r->err = errno;
	return 0;
}

static void pair(int *a, int *b)
{
	struct sockaddr_in s = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t l = sizeof s;
	int ls = socket(AF_INET, SOCK_STREAM, 0), small = 16384;
	setsockopt(ls, SOL_SOCKET, SO_RCVBUF, &small, sizeof small);
	bind(ls, (void *)&s, sizeof s);
	listen(ls, 1);
	getsockname(ls, (void *)&s, &l);
	*a = socket(AF_INET, SOCK_STREAM, 0);
	setsockopt(*a, SOL_SOCKET, SO_SNDBUF, &small, sizeof small);
	if (connect(*a, (void *)&s, sizeof s)) { perror("connect"); exit(1); }
	*b = accept(ls, 0, 0);
	close(ls);
}

/* style 0: MSG_MORE, 1: a cork, 2: both; shut: closed as soon as a send says EAGAIN */
static int one(int style, int shut)
{
	static unsigned char b[9000];
	int a, on = 1, off = 0, again = 0;
	unsigned long sent = 0, goal = 400000 + rnd(150000);
	struct reader r = { .sleep_ms = 20 + (int)rnd(40) };
	pthread_t t;
	pair(&a, &r.fd);
	pthread_create(&t, 0, reader, &r);
	while (sent < goal) {
		int small = rnd(3) != 0, flags = MSG_DONTWAIT | (style != 1 && small ? MSG_MORE : 0);
		size_t n = small ? 1 + rnd(300) : 1 + rnd(sizeof b);
		if (style && !rnd(4)) setsockopt(a, IPPROTO_TCP, TCP_CORK, rnd(2) ? &on : &off, sizeof on);
		for (size_t i = 0; i < n; i++) b[i] = at(sent + i);
		ssize_t k = send(a, b, n, flags);
		if (k > 0) { sent += (unsigned long)k; continue; }
		if (k < 0 && errno != EAGAIN) { printf("FAIL send: %s\n", strerror(errno)); return 1; }
		again++;
		if (shut && again > 1) {   /* a few held bytes, then the end */
			n = 1 + rnd(200);
			for (size_t i = 0; i < n; i++) b[i] = at(sent + i);
			k = send(a, b, n, MSG_DONTWAIT | MSG_MORE);
			if (k > 0) sent += (unsigned long)k;
			break;
		}
		struct pollfd p = { .fd = a, .events = POLLOUT };
		if (poll(&p, 1, 3000) != 1) { printf("FAIL style %d: no room again after %lu bytes\n", style, sent); return 1; }
	}
	close(a);
	pthread_join(t, 0);
	close(r.fd);
	if (r.err || r.wrong || r.got != sent) {
		printf("FAIL style %d%s: took %lu bytes, %lu came%s", style, shut ? ", closed while shut" : "", sent, r.got, r.err ? ", the read failed" : "");
		if (r.wrong) printf(", the first wrong one at %lu", r.wrong_at);
		printf(" (%d times EAGAIN)\n", again);
		return 1;
	}
	return again ? 0 : 2;
}

int main(int c, char **v)
{
	int bad = 0, shut_rounds = 0;
	seed = c > 1 ? (unsigned)atoi(v[1]) : 1;
	for (int i = 0; i < ROUNDS; i++) {
		int r = one(i % 3, i / 3 % 2);
		if (r == 1) bad++;
		if (r == 0) shut_rounds++;
	}
	if (!bad && shut_rounds < ROUNDS / 2) { printf("FAIL the window shut in %d of %d rounds only\n", shut_rounds, ROUNDS); bad = 1; }
	puts(bad ? "FAIL" : "OK");
	return !!bad;
}
