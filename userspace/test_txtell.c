/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A network card hears of every frame it is to send, also where it is told once for
 * several. A frame it was not told of lies on its ring until somebody sends another,
 * so everybody here sends one thing and waits for what comes of it, and nobody may
 * wait for as long as a second:
 *   1. one byte there and back on each of some connections, thousands of times;
 *   2. what comes back on a new connection, more than the far end sends before it has
 *      an ACK. Nobody reads before all of it is there, so that only the kernel's
 *      receive side sends anything: first one connection at a time, with nobody else
 *      to tell the card, then some at once;
 *   3. the first again while other tasks keep the card's ring full.
 *   test_txtell [ADDR [PORT [DEVICE]]]: by default the test machine's echo service,
 *   10.0.2.100 port 7 on eth0
 * Prints OK, or OK when there is no such service. */
#include <arpa/inet.h>
#include <errno.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

enum { TASKS = 4, BYTES = 1500, FRESH = 60, BACK = 40000, PATIENCE = 1000 };   /* the last in ms */

static struct sockaddr_in far;
static const char *card = "eth0";
static volatile int flood;
static int late;            /* waits past PATIENCE, all tasks */
static double longest;      /* ms */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6; }

static void took(double ms)
{
	pthread_mutex_lock(&lock);
	if (ms > longest) longest = ms;
	if (ms >= PATIENCE) late++;
	pthread_mutex_unlock(&lock);
}

static int dial(void)
{
	int s = socket(AF_INET, SOCK_STREAM, 0), one = 1;
	setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
	if (connect(s, (struct sockaddr *)&far, sizeof far) == 0) return s;
	close(s);
	return -1;
}

/* n bytes there and back; 0 when the connection is of no use any more */
static int round_trip(int s, size_t n)
{
	static const uint8_t out[BACK];
	uint8_t in[BACK];
	double t0 = now();
	if (write(s, out, n) != (ssize_t)n) return 0;
	struct pollfd p = { .fd = s, .events = POLLIN };
	int there = 0;
	if (poll(&p, 1, 5 * PATIENCE) > 0)
		while (ioctl(s, FIONREAD, &there) == 0 && there < (int)n && now() - t0 < 5 * PATIENCE) usleep(200);
	took(now() - t0);
	return there == (int)n && read(s, in, n) == (ssize_t)n;
}

static void *bytes(void *arg)
{
	int s = dial();
	long i = 0;
	while (s >= 0 && i < BYTES && round_trip(s, 1)) i++;
	if (s >= 0) close(s);
	*(long *)arg = i;
	return NULL;
}

static void *fresh(void *arg)
{
	long i = 0;
	for (; i < FRESH; i++) {
		int s = dial();
		int ok = s >= 0 && round_trip(s, BACK);
		if (s >= 0) close(s);
		if (!ok) break;
	}
	*(long *)arg = i;
	return NULL;
}

/* Frames of the type kept for experiments: whoever gets them drops them. */
static void *fill(void *arg)
{
	(void)arg;
	uint8_t f[60] = { [12] = 0x88, [13] = 0xb5 };
	int s = socket(AF_PACKET, SOCK_RAW, 0);
	struct sockaddr_ll to = { .sll_family = AF_PACKET, .sll_ifindex = (int)if_nametoindex(card), .sll_halen = 6 };
	while (flood) if (sendto(s, f, sizeof f, 0, (struct sockaddr *)&to, sizeof to) < 0 && errno != ENOBUFS) usleep(1000);
	close(s);
	return NULL;
}

/* 1 when every one of n tasks did all of its want rounds and nobody waited long */
static int part(const char *what, void *(*fn)(void *), int n, long want)
{
	pthread_t t[TASKS];
	long did[TASKS], least = want;
	double t0 = now();
	late = 0;
	longest = 0;
	for (int i = 0; i < n; i++) pthread_create(&t[i], NULL, fn, &did[i]);
	for (int i = 0; i < n; i++) { pthread_join(t[i], NULL); if (did[i] < least) least = did[i]; }
	printf("%s: %d x %ld of %ld in %.0f ms, the longest %.1f ms\n", what, n, least, want, now() - t0, longest);
	if (least == want && !late) return 1;
	printf("FAIL %s: %d waited for a second and more\n", what, late);
	return 0;
}

int main(int argc, char **argv)
{
	far.sin_family = AF_INET;
	far.sin_port = htons((uint16_t)(argc > 2 ? atoi(argv[2]) : 7));
	inet_pton(AF_INET, argc > 1 && strchr(argv[1], '.') ? argv[1] : "10.0.2.100", &far.sin_addr);
	if (argc > 3) card = argv[3];
	alarm(100);
	int s = dial();
	if (s < 0) { printf("nobody answers there: %s\nOK\n", strerror(errno)); return 0; }
	close(s);
	int ok = part("one byte", bytes, TASKS, BYTES);
	ok &= part("alone", fresh, 1, FRESH);
	ok &= part("together", fresh, TASKS, FRESH);
	pthread_t f[2];
	flood = 1;
	for (int i = 0; i < 2; i++) pthread_create(&f[i], NULL, fill, NULL);
	ok &= part("ring full", bytes, TASKS, BYTES / 5);
	flood = 0;
	for (int i = 0; i < 2; i++) pthread_join(f[i], NULL);
	puts(ok ? "OK" : "FAIL");
	return !ok;
}
