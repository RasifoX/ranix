/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* poll, select and epoll hear of an event when it happens, whatever kind of file it is.
 * Ranix let some kinds (terminals, inotify, signalfd) wait for the next look, up to 100 ms
 * later: typing over ssh had that delay. Each kind gets an event while a thread waits; the
 * median of the waits has to be short. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define ROUNDS 9
static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

/* one kind: fd is waited for, fire makes the event, quiet takes it away again */
struct kind { const char *name; int fd; short events; void (*fire)(void); void (*quiet)(void); };
static int p[2], u[2], pt, ptm, ino, sfd, tfd, efd, pfd, dgram[2];
static pid_t child;
static char dir[] = "/tmp/pollpromptXXXXXX", name[64];
static char junk[70000];

static void pipe_in(void)  { if (write(p[1], "x", 1) != 1) perror("write"); }
static void pipe_out(void) { if (read(p[0], junk, 1) != 1) perror("read"); }
static void unix_in(void)  { if (write(u[1], "x", 1) != 1) perror("write"); }
static void unix_out(void) { if (read(u[0], junk, 1) != 1) perror("read"); }
static void term_in(void)  { if (write(ptm, "x", 1) != 1) perror("write"); }
static void term_out(void) { if (read(pt, junk, 1) != 1) perror("read"); }
static void mast_in(void)  { if (write(pt, "x", 1) != 1) perror("write"); }
static void mast_out(void) { if (read(ptm, junk, 1) != 1) perror("read"); }
static void ino_in(void)   { close(open(name, O_CREAT | O_WRONLY, 0600)); }
static void ino_out(void)  { if (read(ino, junk, sizeof junk) <= 0) perror("read"); unlink(name); }
static void sig_in(void)   { kill(getpid(), SIGUSR2); }
static void sig_out(void)  { if (read(sfd, junk, sizeof(struct signalfd_siginfo)) <= 0) perror("read"); }
static void tim_in(void)   { struct itimerspec t = { .it_value.tv_nsec = 1 }; timerfd_settime(tfd, 0, &t, 0); }
static void tim_out(void)  { if (read(tfd, junk, 8) != 8) perror("read"); }
static void evt_in(void)   { eventfd_write(efd, 1); }
static void evt_out(void)  { eventfd_t v; eventfd_read(efd, &v); }
static void pid_in(void)   { kill(child, SIGKILL); }
static void room_in(void)  { while (recv(dgram[1], junk, sizeof junk, MSG_DONTWAIT) > 0) ; }
static void room_out(void) { while (send(dgram[0], junk, 1000, MSG_DONTWAIT) > 0) ; }
static void none(void)     { }

static volatile double fired;
static struct kind *cur;
static void *later(void *x)
{
	(void)x;
	usleep(12000 + rand() % 5000);
	fired = now();
	cur->fire();
	return 0;
}

static int cmp(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }

/* how: 0 poll, 1 epoll, 2 select */
static double wait_for(struct kind *k, int how)
{
	pthread_t t;
	int n = 0, ep = -1;
	cur = k;
	if (how == 1) {
		struct epoll_event e = { .events = (unsigned)k->events };
		ep = epoll_create1(0);
		if (epoll_ctl(ep, EPOLL_CTL_ADD, k->fd, &e)) { perror("epoll_ctl"); return 1e9; }
	}
	pthread_create(&t, 0, later, 0);
	if (how == 0) { struct pollfd f = { k->fd, k->events, 0 }; n = poll(&f, 1, 2000); }
	if (how == 1) { struct epoll_event e; n = epoll_wait(ep, &e, 1, 2000); }
	if (how == 2) {
		fd_set s; FD_ZERO(&s); FD_SET(k->fd, &s);
		struct timeval tv = { 2, 0 };
		n = select(k->fd + 1, k->events == POLLIN ? &s : 0, k->events == POLLIN ? 0 : &s, 0, &tv);
	}
	double d = now();
	pthread_join(t, 0);
	d -= fired;
	if (ep >= 0) close(ep);
	return n == 1 ? d : 1e9;
}

int main(void)
{
	static const char *const how[] = { "poll", "epoll", "select" };
	struct termios raw;
	sigset_t s;
	int bad = 0;
	sigemptyset(&s); sigaddset(&s, SIGUSR2);
	sigprocmask(SIG_BLOCK, &s, 0);
	if (pipe(p) || socketpair(AF_UNIX, SOCK_STREAM, 0, u) || socketpair(AF_UNIX, SOCK_DGRAM, 0, dgram)) return 1;
	if (openpty(&ptm, &pt, 0, 0, 0)) { perror("openpty"); return 1; }
	tcgetattr(pt, &raw); cfmakeraw(&raw); tcsetattr(pt, TCSANOW, &raw);
	if (!mkdtemp(dir)) return 1;
	snprintf(name, sizeof name, "%s/f", dir);
	ino = inotify_init1(0);
	inotify_add_watch(ino, dir, IN_CREATE);
	sfd = signalfd(-1, &s, 0);
	tfd = timerfd_create(CLOCK_MONOTONIC, 0);
	efd = eventfd(0, 0);
	struct kind k[] = {
		{ "pipe", p[0], POLLIN, pipe_in, pipe_out },
		{ "unix socket", u[0], POLLIN, unix_in, unix_out },
		{ "room in a unix socket", dgram[0], POLLOUT, room_in, room_out },
		{ "terminal", pt, POLLIN, term_in, term_out },
		{ "terminal's other side", ptm, POLLIN, mast_in, mast_out },
		{ "inotify", ino, POLLIN, ino_in, ino_out },
		{ "signalfd", sfd, POLLIN, sig_in, sig_out },
		{ "timerfd", tfd, POLLIN, tim_in, tim_out },
		{ "eventfd", efd, POLLIN, evt_in, evt_out },
		{ "pidfd", -1, POLLIN, pid_in, none },
	};
	room_out();
	for (unsigned i = 0; i < sizeof k / sizeof *k; i++) for (int h = 0; h < 3; h++) {
		double d[ROUNDS];
		for (int r = 0; r < ROUNDS; r++) {
			if (k[i].fire == pid_in) {
				child = fork();
				if (!child) { pause(); _exit(0); }
				k[i].fd = pfd = (int)syscall(SYS_pidfd_open, child, 0);
			}
			d[r] = wait_for(&k[i], h);
			k[i].quiet();
			if (k[i].fire == pid_in) { close(pfd); waitpid(child, 0, 0); }
		}
		qsort(d, ROUNDS, sizeof *d, cmp);
		if (d[ROUNDS / 2] < 8) continue;
		printf("FAIL %s, %s: heard %.1f ms after it happened (median)\n", k[i].name, how[h], d[ROUNDS / 2]);
		bad = 1;
	}
	rmdir(dir);
	puts(bad ? "FAIL" : "OK");
	return bad;
}
