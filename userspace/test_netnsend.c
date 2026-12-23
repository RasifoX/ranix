/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What ends in the network while the rest of it is at work, on several CPUs at
 * once: network namespaces are made and left with frames still under way, both
 * ends of a connection close in the same instant, with and without bytes nobody
 * read, and others send datagrams to themselves over loopback, each of which has
 * to arrive. A kernel that keeps using what has ended goes wrong here, surely
 * with a memory checker. Prints OK. Usage: test_netnsend [SECONDS] */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>

#define EACH 4   /* tasks of every kind */

static struct shared { unsigned nets, grams, conns; } *n;
static double until;

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static int fail(const char *what)
{
	printf("FAIL %s (errno %d)\n", what, errno);
	return 1;
}

static int bound(int type, struct sockaddr_in *a)
{
	socklen_t len = sizeof *a;
	int s = socket(AF_INET, type, 0);
	memset(a, 0, sizeof *a);
	a->sin_family = AF_INET;
	a->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (s < 0 || bind(s, (void *)a, sizeof *a) || getsockname(s, (void *)a, &len)) return -1;
	return s;
}

static int own_net(void)   /* a namespace of its own with the loopback up: 0, or an errno */
{
	struct ifreq r = { .ifr_name = "lo", .ifr_flags = IFF_UP | IFF_LOOPBACK };
	if (unshare(CLONE_NEWNET)) return errno;
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	int rc = ioctl(s, SIOCSIFFLAGS, &r) ? errno : 0;
	close(s);
	return rc;
}

/* a namespace, a few datagrams nobody reads and half a handshake: gone */
static int nets(void)
{
	while (now() < until) {
		pid_t p = fork();
		if (p == 0) {
			struct sockaddr_in a;
			int e = own_net();
			/* Linux takes them apart later: many at once are too many */
			if (e == ENOSPC || e == ENOMEM) { usleep(20000); _exit(77); }
			if (e) _exit(1);
			int s = socket(AF_INET, SOCK_DGRAM, 0);
			int in = bound(SOCK_DGRAM, &a);
			for (int i = 0; i < 3; i++) sendto(s, "x", 1, 0, (void *)&a, sizeof a);
			int l = bound(SOCK_STREAM, &a);
			int c = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
			listen(l, 1);
			connect(c, (void *)&a, sizeof a);
			_exit(in < 0 || l < 0 ? 3 : 0);
		}
		int st = -1;
		if (p < 0 || waitpid(p, &st, 0) != p || (st && st != 77 << 8))
			return fail("a task with a namespace of its own");
		if (!st) __atomic_fetch_add(&n->nets, 1, __ATOMIC_RELAXED);
	}
	return 0;
}

static int grams(void)
{
	struct sockaddr_in a;
	int in = bound(SOCK_DGRAM, &a);
	for (unsigned i = 0; now() < until; i++) {
		unsigned got = ~i;
		int s = socket(AF_INET, SOCK_DGRAM, 0);
		if (sendto(s, &i, sizeof i, 0, (void *)&a, sizeof a) != sizeof i) return fail("sendto on loopback");
		struct pollfd p = { .fd = in, .events = POLLIN };
		if (poll(&p, 1, 5000) != 1 || recv(in, &got, sizeof got, 0) != sizeof got || got != i)
			return fail("a datagram to oneself did not arrive");
		close(s);
		__atomic_fetch_add(&n->grams, 1, __ATOMIC_RELAXED);
	}
	return 0;
}

static pthread_barrier_t together;
static int ends[2];

static void *closer(void *arg)
{
	(void)arg;
	for (;;) {
		pthread_barrier_wait(&together);
		if (ends[1] < 0) return NULL;
		close(ends[1]);
		pthread_barrier_wait(&together);
	}
}

static int conns(void)
{
	struct sockaddr_in a;
	pthread_t t;
	int l = bound(SOCK_STREAM, &a);
	if (l < 0 || listen(l, 8)) return fail("a listener");
	pthread_barrier_init(&together, NULL, 2);
	if (pthread_create(&t, NULL, closer, NULL)) return fail("a thread");
	for (unsigned i = 0; now() < until; i++) {
		ends[0] = socket(AF_INET, SOCK_STREAM, 0);
		if (connect(ends[0], (void *)&a, sizeof a)) {
			/* 28232 ports, each held a minute by the end that closed first */
			if (errno == EADDRNOTAVAIL) { close(ends[0]); usleep(1000); continue; }
			return fail("connect on loopback");
		}
		ends[1] = accept(l, NULL, NULL);
		if (ends[1] < 0) return fail("accept");
		if (i & 1) send(ends[0], "unread", 6, MSG_NOSIGNAL);
		if (i & 2) send(ends[1], "unread", 6, MSG_NOSIGNAL);
		pthread_barrier_wait(&together);
		close(ends[0]);
		pthread_barrier_wait(&together);
		__atomic_fetch_add(&n->conns, 1, __ATOMIC_RELAXED);
	}
	ends[1] = -1;
	pthread_barrier_wait(&together);
	pthread_join(t, NULL);
	return 0;
}

int main(int argc, char **argv)
{
	int (*kind[])(void) = { nets, grams, conns }, bad = 0;
	int secs = argc > 1 ? atoi(argv[1]) : 8;
	setvbuf(stdout, NULL, _IONBF, 0);
	n = mmap(NULL, sizeof *n, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (n == MAP_FAILED) return fail("mmap");
	if ((errno = own_net())) return fail("a namespace for the test");
	until = now() + secs;
	for (int i = 0; i < 3 * EACH; i++)
		if (fork() == 0) { alarm((unsigned)secs + 30); _exit(kind[i % 3]()); }
	for (int st; wait(&st) > 0; ) if (st) { printf("FAIL a task ended with status 0x%x\n", st); bad = 1; }
	printf("%u namespaces, %u datagrams, %u connections\n", n->nets, n->grams, n->conns);
	if (!n->nets || !n->grams || !n->conns) { printf("FAIL one kind did nothing\n"); bad = 1; }
	if (!bad) printf("OK\n");
	return bad;
}
