/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * Connections of one machine with itself, several CPUs at once, about 2 s each:
 * echo: connect, bytes there and back checked, closed in four ways, ports used again;
 * port: two sockets bound to one port connect to one peer together: one gets it;
 * listen: a listener closes while others connect: each connect ends, and so does a read;
 * shutdown: one thread ends a connection that two others send and receive on.
 * Prints "OK tcprace" or what was wrong.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static volatile int bad;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void wrong(const char *what, long a)
{
	if (__atomic_add_fetch(&bad, 1, __ATOMIC_SEQ_CST) < 6) printf("FAIL tcprace: %s %ld errno %d\n", what, a, errno);
}

static struct sockaddr_in at(int port)
{
	return (struct sockaddr_in){ .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
}

static int sock(void)
{
	int s = socket(AF_INET, SOCK_STREAM, 0), one = 1;
	struct timeval t = { 5, 0 };
	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof t);
	setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &t, sizeof t);
	return s;
}

static int listener(int port)
{
	struct sockaddr_in a = at(port);
	int s = sock();
	if (bind(s, (void *)&a, sizeof a) || listen(s, 64)) { wrong("listen", port); close(s); return -1; }
	return s;
}

static int all(int s, char *b, int n, int out)
{
	for (int d = 0; d < n;) {
		ssize_t r = out ? send(s, b + d, n - d, 0) : recv(s, b + d, n - d, 0);
		if (r <= 0) return -1;
		d += r;
	}
	return 0;
}

/* ── echo ── */
#define PAIRS 4
#define END 0x7fffffff
static volatile long trips;
static void *server(void *v)
{
	int ls = (int)(intptr_t)v, n;
	static __thread char b[30000];
	for (int c; (c = accept(ls, NULL, NULL)) >= 0; close(c)) {
		if (all(c, (char *)&n, 4, 0)) { wrong("the length", c); continue; }
		if (n == END) { close(c); break; }
		if (all(c, b, n, 0) || all(c, b, n, 1)) { wrong("the echo", n); continue; }
		recv(c, b, 1, 0);   /* the other side's end, whichever way */
	}
	return NULL;
}
static void *client(void *v)
{
	struct sockaddr_in a = at(7000 + (int)(intptr_t)v);
	static __thread char b[30000], e[30000];
	unsigned r = (unsigned)(intptr_t)v + 1;
	long i = 0;
	for (double end = now() + 2; ; i++) {
		int over = now() > end, n = over ? END : 1 + (r = r * 1103515245 + 12345) % (i % 8 ? 200 : 29999), s = sock();
		if (connect(s, (void *)&a, sizeof a)) { wrong("connect", i); close(s); if (over) break; continue; }
		if (all(s, (char *)&n, 4, 1)) wrong("send", i);
		if (over) { close(s); break; }
		for (int k = 0; k < n; k++) b[k] = (char)(r + k * 7);
		if (all(s, b, n, 1) || all(s, e, n, 0)) wrong("the echo's way", n);
		else if (memcmp(b, e, n)) wrong("other bytes came back", n);
		if (i % 4 == 1) shutdown(s, SHUT_WR);
		if (i % 4 == 2) { struct linger l = { 1, 0 }; setsockopt(s, SOL_SOCKET, SO_LINGER, &l, sizeof l); }
		close(s);
	}
	__atomic_add_fetch(&trips, i, __ATOMIC_SEQ_CST);
	return NULL;
}
static void echo(void)
{
	pthread_t t[2 * PAIRS];
	int ls[PAIRS];
	for (int i = 0; i < PAIRS; i++) {
		if ((ls[i] = listener(7000 + i)) < 0) return;
		struct timeval none = { 0 };
		setsockopt(ls[i], SOL_SOCKET, SO_RCVTIMEO, &none, sizeof none);
		pthread_create(&t[i], NULL, server, (void *)(intptr_t)ls[i]);
		pthread_create(&t[PAIRS + i], NULL, client, (void *)(intptr_t)i);
	}
	for (int i = 0; i < 2 * PAIRS; i++) pthread_join(t[i], NULL);
	for (int i = 0; i < PAIRS; i++) close(ls[i]);
	printf("tcprace echo: %ld connections\n", trips);
}

/* ── port ── */
static pthread_barrier_t gate;
static int ends[2], fds[2];
static volatile int over;
static void *claimer(void *v)
{
	int me = (int)(intptr_t)v;
	struct sockaddr_in a = at(7010);
	for (;;) {
		pthread_barrier_wait(&gate);
		if (over) return NULL;
		ends[me] = connect(fds[me], (void *)&a, sizeof a) ? errno : 0;
		pthread_barrier_wait(&gate);
	}
}
static void port(void)
{
	int ls = listener(7010), n = 0, one = 1;
	pthread_t t[2];
	pthread_barrier_init(&gate, NULL, 3);
	for (int i = 0; i < 2; i++) pthread_create(&t[i], NULL, claimer, (void *)(intptr_t)i);
	for (double end = now() + 2; now() < end; n++) {
		struct sockaddr_in a = at(20000 + n % 20000);
		for (int i = 0; i < 2; i++) {
			fds[i] = sock();
			setsockopt(fds[i], SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
			if (bind(fds[i], (void *)&a, sizeof a)) wrong("bind to one port", n);
		}
		pthread_barrier_wait(&gate);
		pthread_barrier_wait(&gate);
		if (!ends[0] == !ends[1]) wrong("one port, one peer: how many got it", !ends[0] + !ends[1]);
		else if (ends[0] + ends[1] != EADDRNOTAVAIL && ends[0] + ends[1] != EADDRINUSE) wrong("the other heard", ends[0] + ends[1]);
		int c = accept(ls, NULL, NULL);
		struct linger l = { 1, 0 };
		for (int i = 0; i < 2; i++) { setsockopt(fds[i], SOL_SOCKET, SO_LINGER, &l, sizeof l); close(fds[i]); }
		if (c < 0) wrong("accept", n); else close(c);
	}
	over = 1;
	pthread_barrier_wait(&gate);
	for (int i = 0; i < 2; i++) pthread_join(t[i], NULL);
	close(ls);
	printf("tcprace port: %d rounds\n", n);
}

/* ── listen ── */
static volatile long came, refused;
static void *knocker(void *v)
{
	struct sockaddr_in a = at(7020);
	char c;
	(void)v;
	while (!over) {
		int s = sock();
		if (connect(s, (void *)&a, sizeof a)) {
			if (errno != ECONNREFUSED && errno != ECONNRESET) wrong("connect to a listener that closes", 0);
			__atomic_add_fetch(&refused, 1, __ATOMIC_RELAXED);
		} else {
			send(s, "x", 1, 0);   /* a listener gone in the middle is heard of by an answer */
			if (recv(s, &c, 1, 0) < 0 && errno != ECONNRESET) wrong("a read nobody ends", 0);
			__atomic_add_fetch(&came, 1, __ATOMIC_RELAXED);
		}
		close(s);
	}
	return NULL;
}
static void listening(void)
{
	pthread_t t[3];
	over = 0;
	for (int i = 0; i < 3; i++) pthread_create(&t[i], NULL, knocker, NULL);
	for (double end = now() + 2; now() < end;) {
		int ls = listener(7020);
		for (int i = 0; i < 3; i++) { int c = accept4(ls, NULL, NULL, SOCK_NONBLOCK); if (c >= 0) close(c); else usleep(50); }
		close(ls);
	}
	over = 1;
	for (int i = 0; i < 3; i++) pthread_join(t[i], NULL);
	printf("tcprace listen: %ld connected, %ld refused\n", came, refused);
}

/* ── shutdown ── */
static void *pour(void *v) { char b[4000] = { 0 }; while (send((int)(intptr_t)v, b, sizeof b, 0) > 0) { } return NULL; }
static void *drink(void *v)
{
	char b[4000];
	ssize_t r;
	while ((r = recv((int)(intptr_t)v, b, sizeof b, 0)) > 0) { }
	if (r < 0 && errno != ECONNRESET) wrong("the reader's end", r);
	return NULL;
}
static void shutting(void)
{
	int ls = listener(7030), n = 0;
	struct sockaddr_in a = at(7030);
	for (double end = now() + 2; now() < end; n++) {
		pthread_t t[2];
		int s = sock(), c;
		if (connect(s, (void *)&a, sizeof a) || (c = accept(ls, NULL, NULL)) < 0) { wrong("a pair", n); close(s); continue; }
		pthread_create(&t[0], NULL, pour, (void *)(intptr_t)s);
		pthread_create(&t[1], NULL, drink, (void *)(intptr_t)c);
		usleep(n % 7 * 60);
		shutdown(s, n & 1 ? SHUT_WR : SHUT_RDWR);
		for (int i = 0; i < 2; i++) pthread_join(t[i], NULL);
		close(s); close(c);
	}
	close(ls);
	printf("tcprace shutdown: %d rounds\n", n);
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	signal(SIGPIPE, SIG_IGN);
	echo(); port(); listening(); shutting();
	if (bad) { printf("FAIL tcprace: %d\n", bad); return 1; }
	printf("OK tcprace\n");
	return 0;
}
