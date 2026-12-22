/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* An event costs what it costs, whether 10 files are watched or 10,000: write, epoll_wait,
 * read, with all the other files silent. So do one more watch and its end. */
#include <stdio.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#define FEW   10
#define MANY  10000
#define TURNS 2000

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

static int fd[MANY];

/* microseconds for a turn, the best of seven tries */
static double turn(int ep, int n)
{
	double best = 1e9;
	for (int k = 0; k < 7; k++) {
		int turns = k ? TURNS : 50;   /* the first try only finds out if this takes for ever */
		double t = now();
		for (int i = 0; i < turns; i++) {
			struct epoll_event e;
			int who = (int)((unsigned)i * 7919u % (unsigned)n);
			eventfd_t v;
			if (eventfd_write(fd[who], 1) || epoll_wait(ep, &e, 1, 1000) != 1 || e.data.fd != fd[who] || eventfd_read(fd[who], &v)) {
				puts("FAIL: the wrong event, or none");
				exit(1);
			}
		}
		t = (now() - t) / turns;
		if (t < best) best = t;
		if (t > 100) break;
	}
	return best;
}

static double watch(int ep)
{
	int one = eventfd(0, 0);
	double best = 1e9;
	for (int k = 0; k < 5; k++) {
		double t = now();
		for (int i = 0; i < 200; i++) {
			struct epoll_event e = { .events = EPOLLIN, .data.fd = one };
			if (epoll_ctl(ep, EPOLL_CTL_ADD, one, &e) || epoll_ctl(ep, EPOLL_CTL_DEL, one, 0)) { perror("FAIL: epoll_ctl"); exit(1); }
		}
		t = (now() - t) / 200;
		if (t < best) best = t;
	}
	close(one);
	return best;
}

int main(void)
{
	struct rlimit r = { MANY + 100, MANY + 100 };
	if (setrlimit(RLIMIT_NOFILE, &r)) { getrlimit(RLIMIT_NOFILE, &r); r.rlim_cur = r.rlim_max; setrlimit(RLIMIT_NOFILE, &r); }
	int ep = epoll_create1(0), n = 0;
	double t[2], w[2];
	for (int k = 0; k < 2; k++) {
		for (; n < (k ? MANY : FEW); n++) {
			struct epoll_event e = { .events = EPOLLIN };
			e.data.fd = fd[n] = eventfd(0, EFD_NONBLOCK);
			if (fd[n] < 0 || epoll_ctl(ep, EPOLL_CTL_ADD, fd[n], &e)) { perror("FAIL: set up"); return 1; }
		}
		t[k] = turn(ep, n);
		w[k] = watch(ep);
	}
	printf("a turn: %.2f us with %d, %.2f us with %d; a watch: %.2f us, %.2f us\n", t[0], FEW, t[1], MANY, w[0], w[1]);
	/* the many do not fit the caches as the few do: that may cost, the number itself may not */
	int bad = t[1] > 6 * t[0] + 1 || w[1] > 6 * w[0] + 1;
	puts(bad ? "FAIL: the more files, the slower" : "OK");
	return bad;
}
