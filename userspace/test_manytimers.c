/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Timers of one program do not depend on how many others have.
 *   1. 4 processes with 200 POSIX timers each: every one fires, once, with its own
 *      value (Ranix had 256 for the whole machine).
 *   2. a timer set again a thousand times while its signal is blocked leaves one
 *      signal behind, not a thousand; one deleted at most that one (Linux 6.1
 *      delivers it, newer ones do not).
 *   3. what it costs to set a timerfd, and how late a 1 ms one is read, alone and
 *      beside 3000 others that are set for tomorrow.
 *   4. a CPU-time timer goes off after the CPU time it was set to.
 *   5. a timer and a timerfd of 1 ns that nobody attends to leave the CPU to the
 *      programs, and what they missed is counted when somebody does.
 *   6. set to the largest time there is they do not go off (it wrapped).
 * The bounds are against the same thing alone, the least of a few turns each. */
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PROCS  4
#define EACH   200
#define HOLD   3        /* processes of ... */
#define FDS    1000     /* ... so many timerfds */

static int bad;
#define FAIL(...) do { printf("FAIL: " __VA_ARGS__); putchar('\n'); bad = 1; } while (0)

static long long clock_ns(clockid_t c)
{
	struct timespec t;
	clock_gettime(c, &t);
	return t.tv_sec * 1000000000ll + t.tv_nsec;
}
static long long now_ns(void) { return clock_ns(CLOCK_MONOTONIC); }

static struct itimerspec in(long long ns, long long every)
{
	struct itimerspec s = { { every / 1000000000, every % 1000000000 }, { ns / 1000000000, ns % 1000000000 } };
	return s;
}

/* the kernel's own calls: ids are small numbers, no thread of the C library */
static int make(clockid_t c, int sig, int value, int *id)
{
	struct sigevent ev;
	memset(&ev, 0, sizeof ev);
	ev.sigev_notify = SIGEV_SIGNAL;
	ev.sigev_signo = sig;
	ev.sigev_value.sival_int = value;
	return (int)syscall(SYS_timer_create, c, &ev, id);
}
static int set(int id, long long ns, long long every)
{
	struct itimerspec s = in(ns, every);
	return (int)syscall(SYS_timer_settime, id, 0, &s, NULL);
}

static int many(void)
{
	static char seen[EACH];
	int id[EACH], got = 0;
	sigset_t rt;
	sigemptyset(&rt); sigaddset(&rt, SIGRTMIN);
	sigprocmask(SIG_BLOCK, &rt, NULL);
	for (int i = 0; i < EACH; i++)
		if (make(CLOCK_MONOTONIC, SIGRTMIN, i, &id[i])) { printf("timer %d: %s\n", i, strerror(errno)); return 1; }
	for (int i = 0; i < EACH; i++)
		if (set(id[i], 20000000 + i * 100000, 0)) { printf("timer_settime %d: %s\n", i, strerror(errno)); return 1; }
	for (;;) {
		siginfo_t si;
		struct timespec to = { 0, 500000000 };
		if (sigtimedwait(&rt, &si, &to) < 0) break;
		int v = si.si_value.sival_int;
		if (si.si_code != SI_TIMER || v < 0 || v >= EACH || seen[v]++) { printf("a signal too many: value %d\n", v); return 1; }
		got++;
	}
	if (got != EACH) printf("%d of %d timers fired\n", got, EACH);
	return got != EACH;
}

static int pending_after(int rounds, int drop)
{
	sigset_t rt, p;
	siginfo_t si;
	struct timespec no = { 0, 0 };
	int id, n = 0;
	sigemptyset(&rt); sigaddset(&rt, SIGRTMIN + 1);
	sigprocmask(SIG_BLOCK, &rt, NULL);
	if (make(CLOCK_MONOTONIC, SIGRTMIN + 1, 0, &id)) return -1;
	for (int i = 0; i < rounds; i++) {
		if (set(id, 1000, 0)) return -1;
		for (long long t = now_ns(); now_ns() - t < 1000000000; ) {
			sigpending(&p);
			if (sigismember(&p, SIGRTMIN + 1)) break;
		}
	}
	if (drop) syscall(SYS_timer_delete, id);
	while (sigtimedwait(&rt, &si, &no) > 0) n++;
	if (!drop) syscall(SYS_timer_delete, id);
	return n;
}

static void least(long *v, long x) { if (x < *v) *v = x; }
static int by_size(const void *a, const void *b)
{
	long x = *(const long *)a, y = *(const long *)b;
	return x < y ? -1 : x > y;
}

/* ns a timerfd_settime takes, one that is due long before all others: the fastest hundred */
static long cost(int fd)
{
	long best = LONG_MAX;
	for (int i = 0; i < 40; i++) {
		long long t = now_ns();
		for (int j = 0; j < 100; j++) {
			struct itimerspec s = in(5000000000ll + j, 0);
			timerfd_settime(fd, 0, &s, NULL);
		}
		least(&best, (long)((now_ns() - t) / 100));
	}
	struct itimerspec off = in(0, 0);
	timerfd_settime(fd, 0, &off, NULL);
	return best;
}

/* us a 1 ms timerfd is read late, the median of 60 */
static long late(int fd)
{
	long v[60];
	for (int i = 0; i < 60; i++) {
		uint64_t n;
		struct itimerspec s = in(1000000, 0);
		long long t = now_ns();
		timerfd_settime(fd, 0, &s, NULL);
		if (read(fd, &n, sizeof n) != sizeof n) return LONG_MAX;
		v[i] = (long)((now_ns() - t - 1000000) / 1000);
	}
	qsort(v, 60, sizeof v[0], by_size);
	return v[30];
}

static pid_t child(int (*fn)(void))
{
	int p[2];
	char c = 0;
	if (pipe(p)) return -1;
	pid_t k = fork();
	if (!k) {
		prctl(PR_SET_PDEATHSIG, SIGKILL);
		if (fn() || write(p[1], "+", 1) != 1) _exit(1);
		for (;;) pause();
	}
	close(p[1]);
	if (k > 0 && read(p[0], &c, 1) != 1) c = 0;
	close(p[0]);
	return c ? k : -1;
}
static int hold(void)
{
	struct rlimit l = { FDS + 20, FDS + 20 };
	setrlimit(RLIMIT_NOFILE, &l);
	for (int i = 0; i < FDS; i++) {
		int fd = timerfd_create(CLOCK_MONOTONIC, 0);
		struct itimerspec s = in(86400000000000ll + i * 1000ll, 0);
		if (fd < 0 || timerfd_settime(fd, 0, &s, NULL)) return 1;
	}
	return 0;
}

/* rounds of work in 50 ms, the most of 6 turns */
static long work(void)
{
	long most = 0;
	for (int i = 0; i < 6; i++) {
		long n = 0;
		for (long long t = now_ns(); now_ns() - t < 50000000; ) n++;
		if (n > most) most = n;
	}
	return most;
}

static void unattended(void)
{
	struct itimerspec s = in(1, 1);
	struct timespec no = { 0, 0 };
	uint64_t missed = 0;
	siginfo_t si;
	sigset_t rt;
	int id, fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
	sigemptyset(&rt); sigaddset(&rt, SIGRTMIN + 2);
	sigprocmask(SIG_BLOCK, &rt, NULL);
	long alone = work();
	if (fd < 0 || make(CLOCK_MONOTONIC, SIGRTMIN + 2, 0, &id) || set(id, 1, 1) || timerfd_settime(fd, 0, &s, NULL)) {
		FAIL("timers of 1 ns: %s", strerror(errno));
		return;
	}
	long beside = work();
	memset(&si, 0, sizeof si);
	int sig = sigtimedwait(&rt, &si, &no), over = si.si_overrun;
	if (read(fd, &missed, sizeof missed) < 0) missed = 0;
	syscall(SYS_timer_delete, id);
	close(fd);
	printf("work beside a timer and a timerfd of 1 ns: %ld %%; missed: %d, %llu\n", beside * 100 / alone, over, (unsigned long long)missed);
	if (beside < alone / 2) FAIL("timers nobody attends to take the CPU");
	if (sig != SIGRTMIN + 2 || over < 200000000 || missed < 200000000) FAIL("what they missed");
}

static void never(void)
{
	struct itimerspec s = { { 0, 0 }, { (time_t)(~0ul >> 1), 999999999 } }, g;
	struct timespec wait = { 0, 50000000 };
	uint64_t n;
	sigset_t rt;
	int id, fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
	sigemptyset(&rt); sigaddset(&rt, SIGRTMIN + 3);
	sigprocmask(SIG_BLOCK, &rt, NULL);
	if (fd < 0 || make(CLOCK_MONOTONIC, SIGRTMIN + 3, 0, &id) || syscall(SYS_timer_settime, id, 0, &s, NULL) || timerfd_settime(fd, 0, &s, NULL)) {
		FAIL("timers set to the largest time: %s", strerror(errno));
		return;
	}
	if (sigtimedwait(&rt, NULL, &wait) > 0) FAIL("a timer set to the largest time went off");
	if (read(fd, &n, sizeof n) >= 0) FAIL("a timerfd set to the largest time went off");
	if (timerfd_gettime(fd, &g) || g.it_value.tv_sec < 1000000000) FAIL("it says %lld s are left", (long long)g.it_value.tv_sec);
	syscall(SYS_timer_delete, id);
	close(fd);
}

static volatile sig_atomic_t fired;
static void on(int s) { (void)s; fired = 1; }

int main(void)
{
	int st;
	setvbuf(stdout, NULL, _IONBF, 0);
	for (int i = 0; i < PROCS; i++)
		if (!fork()) _exit(many());
	for (int i = 0, n = 0; i < PROCS; i++)
		if (wait(&st) < 0 || st) { if (!n++) FAIL("not every one of %d timers in %d processes fired", PROCS * EACH, PROCS); }

	int left = pending_after(1000, 0), gone = pending_after(1, 1);
	printf("set again 1000 times with its signal blocked: %d pending, deleted: %d\n", left, gone);
	if (left != 1 || gone < 0 || gone > 1) FAIL("a timer leaves signals of its former settings");

	unattended();
	never();

	long set1 = LONG_MAX, set2 = LONG_MAX, late1 = LONG_MAX, late2 = LONG_MAX;
	pid_t kid[HOLD];
	int fd = timerfd_create(CLOCK_MONOTONIC, 0);
	for (int t = 0; t < 3; t++) {
		least(&set1, cost(fd));
		least(&late1, late(fd));
		for (int i = 0; i < HOLD; i++) if ((kid[i] = child(hold)) < 0) FAIL("no timerfds");
		least(&set2, cost(fd));
		least(&late2, late(fd));
		for (int i = 0; i < HOLD; i++) if (kid[i] > 0) { kill(kid[i], SIGKILL); waitpid(kid[i], NULL, 0); }
	}
	printf("timerfd_settime %ld ns, beside %d others %ld; a 1 ms one is %ld us late, %ld\n", set1, HOLD * FDS, set2, late1, late2);
	if (set2 > 2 * set1 + 500) FAIL("setting a timer costs more the more are set");
	if (late2 > 2 * late1 + 100) FAIL("a timer ends later the more are set");

	int id;
	signal(SIGUSR1, on);
	if (make(CLOCK_PROCESS_CPUTIME_ID, SIGUSR1, 0, &id)) FAIL("CPU-time timer: %s", strerror(errno));
	long long c0 = clock_ns(CLOCK_PROCESS_CPUTIME_ID), t0 = now_ns();
	usleep(50000);   /* standing still is no CPU time */
	int early = fired;
	set(id, 100000000, 0);
	while (!fired && now_ns() - t0 < 20000000000ll) ;
	long used = (long)((clock_ns(CLOCK_PROCESS_CPUTIME_ID) - c0) / 1000000);
	printf("a timer of 100 ms CPU time went off after %ld ms\n", used);
	if (!fired || early || used < 98 || used > 130) FAIL("CPU-time timer");
	syscall(SYS_timer_delete, id);
	puts(bad ? "FAIL" : "OK");
	return bad;
}
