/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A receive that gives up, by its time limit (SO_RCVTIMEO, socket(7)) or a
 * signal, is no longer waiting: what arrives or closes later is not its
 * business, also when the task that waited has ended. AF_UNIX pairs of three
 * types, UDP, TCP and netlink; recvfrom, recvmsg and read. */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/netlink.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int bad;
struct ask { int fd, how; int err; long ms; int done; };
static void none(int s) { (void)s; }

static void *waiter(void *a)
{
	struct ask *q = a;
	char b[64];
	struct iovec v = { b, sizeof b };
	struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1 };
	struct timespec s, e;
	clock_gettime(CLOCK_MONOTONIC, &s);
	long r = q->how == 0 ? recvfrom(q->fd, b, sizeof b, 0, NULL, NULL) : q->how == 1 ? recvmsg(q->fd, &m, 0) : read(q->fd, b, sizeof b);
	q->err = r < 0 ? errno : 0;
	clock_gettime(CLOCK_MONOTONIC, &e);
	q->ms = (e.tv_sec - s.tv_sec) * 1000 + (e.tv_nsec - s.tv_nsec) / 1000000;
	__atomic_store_n(&q->done, 1, __ATOMIC_RELEASE);
	return NULL;
}

/* fd's receive gives up in a thread that ends; other threads come and go; then the far side speaks and closes */
static void one(const char *what, int fd, int far, int how, int sig)
{
	struct timeval t = { 0, sig ? 0 : 20000 };
	if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof t)) { printf("FAIL: %s: SO_RCVTIMEO\n", what); bad = 1; }
	struct ask q = { fd, how, 0, 0, 0 };
	pthread_t p;
	pthread_create(&p, NULL, waiter, &q);
	/* again until it has ended: a signal may come before the receive has begun */
	while (sig && !__atomic_load_n(&q.done, __ATOMIC_ACQUIRE)) { usleep(10000); pthread_kill(p, SIGUSR1); }
	pthread_join(p, NULL);
	int want = sig ? EINTR : EAGAIN;
	if (q.err != want || (!sig && q.ms < 10)) { printf("FAIL: %s, how %d: %s after %ld ms\n", what, how, strerror(q.err), q.ms); bad = 1; }
	for (int i = 0; i < 4; i++) { pid_t c = fork(); if (!c) _exit(0); waitpid(c, NULL, 0); }
	if (far >= 0) {
		if (how == 1 && write(far, "x", 1) == 1) { char b; if (recv(fd, &b, 1, MSG_DONTWAIT) != 1 || b != 'x') { printf("FAIL: %s: the byte after\n", what); bad = 1; } }
		close(far);
	}
	close(fd);
}

int main(void)
{
	struct sigaction sa = { .sa_handler = none };
	sigaction(SIGUSR1, &sa, NULL);
	static const struct { const char *n; int t; } ty[] = { { "unix stream", SOCK_STREAM }, { "unix dgram", SOCK_DGRAM }, { "unix seqpacket", SOCK_SEQPACKET } };
	for (int round = 0; round < 3; round++)
		for (int how = 0; how < 3; how++)
			for (int sig = 0; sig < 2; sig++) {
				for (int i = 0; i < 3; i++) {
					int v[2];
					if (socketpair(AF_UNIX, ty[i].t, 0, v)) { printf("FAIL: socketpair\n"); return 1; }
					one(ty[i].n, v[0], v[1], how, sig);
				}
				struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
				socklen_t l = sizeof a;
				int u = socket(AF_INET, SOCK_DGRAM, 0), w = socket(AF_INET, SOCK_DGRAM, 0);
				if (bind(u, (void *)&a, l) == 0 && getsockname(u, (void *)&a, &l) == 0 && connect(w, (void *)&a, l) == 0) one("udp", u, w, how, sig);
				else { close(u); close(w); }
				a.sin_port = 0; l = sizeof a;
				int s = socket(AF_INET, SOCK_STREAM, 0), c = socket(AF_INET, SOCK_STREAM, 0), d = -1;
				if (bind(s, (void *)&a, l) == 0 && listen(s, 1) == 0 && getsockname(s, (void *)&a, &l) == 0 && connect(c, (void *)&a, l) == 0) d = accept(s, NULL, NULL);
				close(s);
				if (d >= 0) one("tcp", c, d, how, sig); else close(c);
				int n = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
				if (n >= 0) one("netlink", n, -1, how, sig);
			}
	puts(bad ? "FAIL" : "OK");
	return bad;
}
