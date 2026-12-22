// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* What becomes of a TCP connect that does not wait, or stops waiting: its answer is
 * kept until poll and SO_ERROR, a read or the next connect has it, and is given once.
 * A refusal that came while connect() was still returning used to be lost, and the
 * program took the socket for connected; a connect that a signal had cut said EALREADY
 * when it was called again (by SA_RESTART too) and did not wait on. Prints OK or FAIL
 * lines; passes on Linux 6.1. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static int fails;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); fails++; } while (0)
#define IS(what, want) do { int got = (what), exp = (want); if (got != exp) FAIL("line %d: %s is %d (%#x), not %d (%#x)", __LINE__, #what, got, got, exp, exp); } while (0)

enum { ERRHUP = POLLIN | POLLOUT | POLLRDHUP | POLLHUP };
static struct sockaddr_in good, bad;   /* a listener; a port nobody listens on */
static int ls;

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }
static int stream(int flags) { return socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | flags, 0); }
static int con(int s, struct sockaddr_in *to) { return connect(s, (void *)to, sizeof *to) ? errno : 0; }
static int bits(int s, int ms) { struct pollfd p = { s, POLLIN | POLLOUT | POLLRDHUP, 0 }; poll(&p, 1, ms); return p.revents; }
static int pending(int s) { int e = -1; socklen_t l = sizeof e; getsockopt(s, SOL_SOCKET, SO_ERROR, &e, &l); return e; }
static int reads(int s) { char b; errno = 0; ssize_t r = recv(s, &b, 1, 0); return r < 0 ? errno : r ? -1 : 0; }

static int port_of(struct sockaddr_in *a, int listens)
{
	int s = stream(0);
	socklen_t l = sizeof *a;
	*a = (struct sockaddr_in){ .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	if (bind(s, (void *)a, sizeof *a) || (listens && listen(s, listens)) || getsockname(s, (void *)a, &l)) { perror("port"); _exit(1); }
	return s;
}

/* every refusal is told of, however soon it comes */
static int early, silent, lost;
static void *refused(void *a)
{
	(void)a;
	for (int i = 0; i < 1500; i++) {
		int s = stream(SOCK_NONBLOCK);
		if (con(s, &bad) != EINPROGRESS) __atomic_add_fetch(&early, 1, __ATOMIC_RELAXED);
		if (!(bits(s, 10000) & POLLERR)) __atomic_add_fetch(&silent, 1, __ATOMIC_RELAXED);
		if (pending(s) != ECONNREFUSED) __atomic_add_fetch(&lost, 1, __ATOMIC_RELAXED);
		close(s);
	}
	return NULL;
}

static void answers(void)
{
	int s = stream(0);
	IS(bits(s, 0), POLLOUT | POLLHUP);   /* never connected */
	IS(con(s, &bad), ECONNREFUSED);
	IS(pending(s), 0);
	IS(bits(s, 0), POLLOUT | POLLHUP);
	IS(con(s, &good), 0);
	close(s);

	s = stream(SOCK_NONBLOCK);           /* by SO_ERROR */
	IS(con(s, &bad), EINPROGRESS);
	IS(bits(s, 10000), ERRHUP | POLLERR);
	IS(listen(s, 1) ? errno : 0, EINVAL);
	IS(pending(s), ECONNREFUSED);
	IS(bits(s, 0), ERRHUP);
	IS(con(s, &good), ECONNABORTED);     /* that attempt's answer, but it was taken */
	IS(con(s, &good), EINPROGRESS);
	IS(bits(s, 10000), POLLOUT);
	IS(con(s, &good), 0);
	IS(con(s, &good), EISCONN);
	IS(listen(s, 1) ? errno : 0, EINVAL);
	close(s);

	s = stream(SOCK_NONBLOCK);           /* by the next connect */
	IS(con(s, &bad), EINPROGRESS);
	IS(bits(s, 10000), ERRHUP | POLLERR);
	IS(con(s, &good), ECONNREFUSED);
	IS(pending(s), 0);
	fcntl(s, F_SETFL, 0);
	IS(con(s, &good), 0);
	IS(bits(s, 0), POLLOUT);
	IS(con(s, &good), EISCONN);
	close(s);

	s = stream(SOCK_NONBLOCK);           /* by a read */
	IS(con(s, &bad), EINPROGRESS);
	IS(bits(s, 10000), ERRHUP | POLLERR);
	IS(reads(s), ECONNREFUSED);
	IS(reads(s), 0);
	IS(con(s, &good), ECONNABORTED);
	close(s);
}

static void ends(void)
{
	struct sockaddr nobody = { .sa_family = AF_UNSPEC };
	for (int reset = 0; reset < 2; reset++) {
		struct sockaddr_in a;
		int l = port_of(&a, 1), s = stream(0);
		IS(con(s, &a), 0);
		int c = accept4(l, NULL, NULL, SOCK_CLOEXEC);
		if (reset) {
			connect(c, &nobody, sizeof nobody);
			while (!(bits(s, 100) & POLLIN)) {}
			IS(bits(s, 0), ERRHUP | POLLERR);
			IS(reads(s), ECONNRESET);
			IS(bits(s, 0), ERRHUP);
		} else {
			shutdown(s, SHUT_WR);
			while (!(bits(c, 100) & POLLIN)) {}
			IS(bits(c, 0), POLLIN | POLLOUT | POLLRDHUP);
			shutdown(c, SHUT_WR);
			while (!(bits(s, 100) & POLLIN)) {}
			IS(bits(s, 0), ERRHUP);
			IS(bits(c, 0), ERRHUP);
		}
		close(c); close(s); close(l);
	}
}

/* ── waits that are cut ──────────────────────────────────── */

static volatile sig_atomic_t rang;
static void rings(int sig) { (void)sig; rang++; }
static void bell(int flags, int ms)
{
	struct sigaction sa = { .sa_handler = rings, .sa_flags = flags };
	struct itimerval it = { .it_value = { 0, ms * 1000 } };
	sigaction(SIGALRM, &sa, NULL);
	rang = 0;
	setitimer(ITIMER_REAL, &it, NULL);
}

/* a listener that answers nobody more: its queue is full */
static int deaf(struct sockaddr_in *a)
{
	int l = port_of(a, 1);
	for (int i = 0; i < 8; i++) {
		int s = stream(SOCK_NONBLOCK);
		con(s, a);
		if (!bits(s, 300)) return l;
	}
	FAIL("the listener's queue does not fill");
	return l;
}

static void *hears_when_rung(void *a)
{
	while (!rang) usleep(1000);
	usleep(20000);
	for (int i = 0; i < 8; i++) accept4(*(int *)a, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
	return NULL;
}
struct call { int fd, e; struct sockaddr_in *to; };
static void *calls(void *a) { struct call *c = a; c->e = con(c->fd, c->to); return NULL; }

static void cuts(void)
{
	struct sockaddr_in a;
	int l = deaf(&a), s = stream(0);
	pthread_t t, u;
	fcntl(l, F_SETFL, O_NONBLOCK);
	for (int i = 0; i < 2; i++) {        /* again: waits on, and is cut again */
		bell(0, 100);
		IS(con(s, &a), EINTR);
		IS(rang, 1);
	}
	IS(bits(s, 0), 0);
	IS(pending(s), 0);
	IS(listen(s, 1) ? errno : 0, EINVAL);
	fcntl(s, F_SETFL, O_NONBLOCK);
	IS(con(s, &a), EALREADY);
	fcntl(s, F_SETFL, 0);
	/* a handler with SA_RESTART: connect goes on; and so does one more that waits */
	struct call c = { s, -1, &a };
	pthread_create(&u, NULL, calls, &c);
	usleep(50000);
	bell(SA_RESTART, 100);
	pthread_create(&t, NULL, hears_when_rung, &l);
	IS(con(s, &a), 0);
	pthread_join(u, NULL);
	IS(c.e, 0);
	IS(con(s, &a), EISCONN);
	pthread_join(t, NULL);
	close(s); close(l);

	l = deaf(&a);
	s = stream(0);
	struct timeval tv = { 0, 150000 };
	setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
	double t0 = now();
	IS(con(s, &a), EINPROGRESS);
	double t1 = now();
	IS(con(s, &a), EALREADY);
	double t2 = now();
	if (t1 - t0 < 0.1 || t2 - t1 < 0.1) FAIL("SO_SNDTIMEO 150 ms: connect took %.0f ms, and again %.0f", (t1 - t0) * 1e3, (t2 - t1) * 1e3);
	close(s); close(l);
}

int main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGPIPE, SIG_IGN);
	ls = port_of(&good, 64);
	port_of(&bad, 0);
	pthread_t t[4];
	for (int i = 0; i < 4; i++) pthread_create(&t[i], NULL, refused, NULL);
	for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
	if (early || silent || lost)
		FAIL("of 6000 refused connects %d did not say EINPROGRESS, %d gave no POLLERR, %d no error", early, silent, lost);
	answers();
	ends();
	cuts();
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
