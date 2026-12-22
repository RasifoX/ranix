/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* No event is lost and none is given twice, with many threads on it: every token written to
 * one of 24 eventfds has to be taken, while other files come, are watched in every way, and
 * are closed. "quiet": the next token is written only when the last was taken, and nobody
 * who waits has a timeout, so a wake that got lost is not hidden by the next one; other
 * threads poll the epoll itself all the while.
 * test_epollthreads [ms for each part] [part]
 * The part "exact" has to be asked for: an epoll_wait without a timeout must not come back
 * empty while another thread looks at the same epoll. Linux 6.1 fails it now and then. */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define OBJ   24
#define END   999u
#define NOISE 1000u
enum { LEVEL, EDGE, ONCE, NESTED, POLL, READ };
static const char *const part[] = { "level", "edge", "oneshot", "nested", "poll", "read" };

static int mode, quiet, exact, obj[OBJ], ep, inner[4], endfd, busy[OBJ];
static long made, taken, moved;
static int stop_write, all_done;
static pthread_mutex_t one_token = PTHREAD_MUTEX_INITIALIZER;
static __thread unsigned long rs;

#define GET(v)    __atomic_load_n(&(v), __ATOMIC_SEQ_CST)
#define SET(v, x) __atomic_store_n(&(v), x, __ATOMIC_SEQ_CST)
#define ADD(v, x) __atomic_add_fetch(&(v), x, __ATOMIC_SEQ_CST)

static unsigned rnd(unsigned n)
{
	if (!rs) rs = (unsigned long)pthread_self() ^ 88172645463325252ul;
	rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17;
	return (unsigned)(rs >> 11) % n;
}
static void die(const char *what) { printf("FAIL %s%s: %s: %s\n", part[mode], quiet ? ", quiet" : "", what, strerror(errno)); fflush(0); _exit(1); }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static void got(long n) { if (n > 0) { ADD(taken, n); ADD(moved, 1); } }
static void ctl(int e, int op, int fd, unsigned ev, unsigned long d)
{
	struct epoll_event v = { .events = ev, .data.u64 = d };
	if (epoll_ctl(e, op, fd, &v)) die("epoll_ctl");
}
static long take(int fd) { eventfd_t v; return eventfd_read(fd, &v) ? 0 : (long)v; }
static unsigned how(unsigned i)
{
	return EPOLLIN | (mode == EDGE || (mode == NESTED && i % 2) ? EPOLLET : 0) | (mode == ONCE ? EPOLLONESHOT | (i % 2 ? EPOLLET : 0) : 0);
}

static int handle(int e, struct epoll_event *ev, int n)
{
	int end = 0;
	for (int i = 0; i < n; i++) {
		unsigned d = ev[i].data.u32;
		if (d >= NOISE) continue;
		if (d == END) { end = 1; continue; }
		if (mode == ONCE && __atomic_exchange_n(&busy[d], 1, __ATOMIC_SEQ_CST)) die("two threads got a oneshot event");
		got(take(obj[d]));
		if (mode == ONCE) { SET(busy[d], 0); ctl(e, EPOLL_CTL_MOD, obj[d], how(d), d); }
	}
	return end;
}

static int patience(void) { return quiet || rnd(4) ? -1 : (int)rnd(20); }

static void *waiter(void *x)
{
	struct epoll_event ev[32], in[32];
	(void)x;
	for (;;) {
		int end = 0, m, n = epoll_wait(ep, ev, rnd(3) ? 1 + rnd(4) : 32, patience());
		if (n < 0 && errno != EINTR) die("epoll_wait");
		if (mode != NESTED) { if (handle(ep, ev, n)) return 0; continue; }
		for (int i = 0; i < n; i++) {
			unsigned d = ev[i].data.u32;
			if (d == END) end = 1;
			else while ((m = epoll_wait(inner[d], in, 1 + rnd(8), 0)) > 0) handle(inner[d], in, m);
		}
		if (end) return 0;
	}
}

static void *poller(void *x)
{
	(void)x;
	for (;;) {
		int r, end;
		if (rnd(2)) {
			struct pollfd p[OBJ + 1];
			unsigned at = rnd(OBJ);
			for (unsigned i = 0; i < OBJ; i++) p[i] = (struct pollfd){ obj[(i + at) % OBJ], POLLIN, 0 };
			p[OBJ] = (struct pollfd){ endfd, POLLIN, 0 };
			r = poll(p, OBJ + 1, patience());
			for (int i = 0; r > 0 && i < OBJ; i++) if (p[i].revents) got(take(p[i].fd));
			end = r > 0 && p[OBJ].revents;
		} else {
			fd_set s;
			int most = endfd, ms = patience();
			struct timeval tv = { 0, ms * 1000 };
			FD_ZERO(&s); FD_SET(endfd, &s);
			for (int i = 0; i < OBJ; i++) { FD_SET(obj[i], &s); if (obj[i] > most) most = obj[i]; }
			r = select(most + 1, &s, 0, 0, ms < 0 ? 0 : &tv);
			for (int i = 0; r > 0 && i < OBJ; i++) if (FD_ISSET(obj[i], &s)) got(take(obj[i]));
			end = r > 0 && FD_ISSET(endfd, &s);
		}
		if (r < 0 && errno != EINTR) die("poll or select");
		if (end) return 0;
	}
}

/* blocked reads, three on each file */
static void *reader(void *x)
{
	while (!GET(all_done)) {
		eventfd_t v;
		if (!eventfd_read(obj[(long)x % 3], &v)) got((long)v);
		else if (errno != EINTR) die("read");
	}
	return 0;
}

static void *writer(void *x)
{
	int n = mode == READ ? 3 : OBJ;
	(void)x;
	while (!GET(stop_write)) {
		if (quiet) pthread_mutex_lock(&one_token);
		ADD(made, 1);
		if (eventfd_write(obj[rnd(n)], 1)) die("write");
		ADD(moved, 1);
		while (quiet && GET(taken) != GET(made) && !GET(all_done)) sched_yield();
		if (quiet) pthread_mutex_unlock(&one_token);
		if (!quiet && !rnd(20)) usleep(rnd(300));
	}
	return 0;
}

static void *peeker(void *x)
{
	(void)x;
	while (!GET(stop_write)) {
		struct pollfd p = { mode == NESTED && rnd(2) ? inner[rnd(4)] : ep, POLLIN, 0 };
		if (poll(&p, 1, 0) < 0) die("poll of the epoll");
	}
	return 0;
}

static void *noise(void *x)
{
	int watched = mode < POLL;
	(void)x;
	while (!GET(stop_write)) {
		int fd = eventfd(rnd(2), EFD_NONBLOCK), two = rnd(3) ? -1 : dup(fd), own = rnd(3) ? -1 : epoll_create1(0);
		int e = mode == NESTED ? inner[rnd(4)] : ep;
		struct epoll_event ev[4];
		if (fd < 0) die("eventfd");
		if (watched) ctl(e, EPOLL_CTL_ADD, fd, EPOLLIN | (rnd(2) ? EPOLLET : 0) | (rnd(3) ? 0 : EPOLLONESHOT), NOISE);
		if (own >= 0) {
			ctl(own, EPOLL_CTL_ADD, fd, EPOLLIN | EPOLLOUT, NOISE);
			if (watched && mode != NESTED && rnd(2)) ctl(ep, EPOLL_CTL_ADD, own, EPOLLIN | EPOLLET, NOISE);
		}
		eventfd_write(fd, 1);
		if (watched && rnd(2)) ctl(e, EPOLL_CTL_MOD, fd, rnd(2) ? EPOLLIN : EPOLLOUT | EPOLLET, NOISE);
		eventfd_write(fd, 1);
		if (rnd(3)) take(fd);
		if (watched && rnd(2)) ctl(e, EPOLL_CTL_DEL, fd, 0, 0);
		if (own >= 0) epoll_wait(own, ev, 4, 0);
		struct pollfd p[2] = { { fd, POLLIN, 0 }, { own, POLLIN, 0 } };
		if (rnd(2)) poll(p, 2, rnd(3));
		if (own >= 0 && rnd(2)) { close(own); own = -1; }
		close(fd);
		if (two >= 0) { eventfd_write(two, 1); close(two); }
		if (own >= 0) close(own);
		ADD(moved, 1);
	}
	return 0;
}

static void nothing(int s) { (void)s; }

static int run(int ms)
{
	pthread_t t[24];
	int nt = 0, users = mode == READ ? 9 : 6;
	struct sigaction a = { .sa_handler = nothing };
	sigaction(SIGUSR1, &a, 0);
	endfd = eventfd(0, 0);
	ep = epoll_create1(0);
	for (int i = 0; i < OBJ; i++) obj[i] = eventfd(0, mode == READ ? EFD_SEMAPHORE : EFD_NONBLOCK);
	for (int i = 0; mode == NESTED && i < 4; i++) {
		inner[i] = epoll_create1(0);
		ctl(ep, EPOLL_CTL_ADD, inner[i], EPOLLIN | (i % 2 && (!quiet || exact) ? EPOLLET : 0), i);
	}
	for (int i = 0; mode < POLL && i < OBJ; i++) ctl(mode == NESTED ? inner[i % 4] : ep, EPOLL_CTL_ADD, obj[i], how(i), i);
	ctl(ep, EPOLL_CTL_ADD, endfd, EPOLLIN, END);
	for (long i = 0; i < users; i++) pthread_create(&t[nt++], 0, mode == POLL ? poller : mode == READ ? reader : waiter, (void *)i);
	for (int i = 0; i < 3; i++) pthread_create(&t[nt++], 0, writer, 0);
	if (quiet && mode < POLL) for (int i = 0; i < 2; i++) pthread_create(&t[nt++], 0, peeker, 0);
	if (!quiet) for (int i = 0; i < 2; i++) pthread_create(&t[nt++], 0, noise, 0);
	double end = now() + ms, last = now();
	for (long seen = -1;;) {
		usleep(2000);
		if (!quiet) pthread_kill(t[rnd(users)], SIGUSR1);
		if (GET(moved) != seen) { seen = GET(moved); last = now(); }
		if (now() - last > 4000) { printf("FAIL %s%s: %ld written, %ld taken, and nobody wakes\n", part[mode], quiet ? ", quiet" : "", GET(made), GET(taken)); fflush(0); return 1; }
		if (now() < end) continue;
		SET(stop_write, 1);
		if (GET(taken) == GET(made) && !pthread_tryjoin_np(t[nt - 1], 0)) { nt--; if (nt == users) break; }
	}
	SET(all_done, 1);
	eventfd_write(endfd, 1);
	for (int i = 0; mode == READ && i < 3; i++) eventfd_write(obj[i], 1000);
	for (int i = 0; i < users; i++) pthread_join(t[i], 0);
	if (GET(taken) < GET(made)) die("tokens left");
	return 0;
}

int main(int c, char **v)
{
	int ms = c > 1 ? atoi(v[1]) : 700, bad = 0;
	setvbuf(stdout, 0, _IOLBF, 0);
	/* each part in a process of its own: what one leaves hanging does not matter to the next */
	for (int i = 0; i < 12; i++) {
		exact = c > 2 && !strcmp(v[2], "exact");
		if (exact ? i != 2 * NESTED + 1 : c > 2 && strcmp(v[2], part[i / 2])) continue;
		pid_t p = fork();
		int st;
		if (!p) { mode = i / 2; quiet = i % 2; _exit(run(ms)); }
		waitpid(p, &st, 0);
		if (WIFSIGNALED(st)) printf("FAIL %s: signal %d\n", part[i / 2], WTERMSIG(st));
		if (st) bad = 1;
	}
	puts(bad ? "FAIL" : "OK");
	return bad;
}
