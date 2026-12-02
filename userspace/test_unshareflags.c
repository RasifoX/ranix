// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* Argument checks in Linux's order. unshare: an unknown flag is EINVAL before
 * any permission check (Ranix took unshare(-1) as success, LTP unshare02);
 * CLONE_THREAD, CLONE_SIGHAND and CLONE_VM succeed for a single-threaded
 * caller and are EINVAL with a second thread; CLONE_SYSVSEM succeeds.
 * timerfd_settime checks the flags and the value before the fd: a bad value on
 * a bad fd is EINVAL, not EBADF; and an fd open on something other than a
 * timerfd is EINVAL for settime and gettime (LTP timerfd_settime01,
 * timerfd_gettime01). The implied flags: unshare(CLONE_NEWNS) in a child that
 * shares its fs with the parent also unshares the fs, so the child's chdir does
 * not move the parent (LTP unshare04), and CLONE_NEWUSER implies CLONE_THREAD,
 * so with a second thread it is EINVAL. Needs root for the mount namespace. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <signal.h>
#include <string.h>
#include <sys/timerfd.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static int err(long r) { return r == -1 ? errno : 0; }

static void *idle(void *a) { pause(); return a; }

static char stk[65536];
static int ns_child(void *a)
{
	(void)a;
	if (unshare(CLONE_NEWNS)) return 2;
	return chdir("/tmp") ? 3 : 0;
}

int main(void)
{
	int e;
	if ((e = err(syscall(SYS_unshare, -1L))) != EINVAL) FAIL("unshare(-1): errno %d, want EINVAL", e);
	if ((e = err(syscall(SYS_unshare, 0x00000040L))) != EINVAL) FAIL("unshare(unknown 0x40): errno %d, want EINVAL", e);
	if ((e = err(unshare(CLONE_SYSVSEM)))) FAIL("unshare(CLONE_SYSVSEM): errno %d", e);
	if ((e = err(unshare(CLONE_THREAD | CLONE_SIGHAND | CLONE_VM)))) FAIL("single-threaded unshare(THREAD|SIGHAND|VM): errno %d", e);
	/* CLONE_NEWNS implies CLONE_FS */
	char cwd[256];
	if (chdir("/")) FAIL("chdir /");
	pid_t c = clone(ns_child, stk + sizeof stk, CLONE_FS | SIGCHLD, NULL);
	int st;
	if (c < 0 || waitpid(c, &st, 0) != c) FAIL("clone CLONE_FS");
	if (!WIFEXITED(st) || WEXITSTATUS(st)) FAIL("child unshare(CLONE_NEWNS)+chdir: status %d", st);
	if (!getcwd(cwd, sizeof cwd) || strcmp(cwd, "/")) FAIL("unshare(CLONE_NEWNS) left the fs shared: the child's chdir moved the parent to %s", cwd);
	pthread_t th;
	if (pthread_create(&th, NULL, idle, NULL)) FAIL("pthread_create");
	if ((e = err(unshare(CLONE_THREAD))) != EINVAL) FAIL("unshare(CLONE_THREAD) with two threads: errno %d, want EINVAL", e);
	if ((e = err(unshare(CLONE_VM))) != EINVAL) FAIL("unshare(CLONE_VM) with two threads: errno %d, want EINVAL", e);
	if ((e = err(unshare(CLONE_NEWUSER))) != EINVAL) FAIL("unshare(CLONE_NEWUSER) with two threads: errno %d, want EINVAL", e);

	struct itimerspec bad = { .it_value = { 0, 1000000000L } }, good = { .it_value = { 1, 0 } };
	if ((e = err(timerfd_settime(-1, 0, &bad, NULL))) != EINVAL) FAIL("timerfd_settime(bad fd, bad value): errno %d, want EINVAL", e);
	if ((e = err(timerfd_settime(-1, 0x40, &good, NULL))) != EINVAL) FAIL("timerfd_settime(bad fd, bad flags): errno %d, want EINVAL", e);
	if ((e = err(timerfd_settime(-1, 0, &good, NULL))) != EBADF) FAIL("timerfd_settime(bad fd): errno %d, want EBADF", e);
	int nfd = open("/dev/null", O_RDONLY);
	if (nfd < 0) FAIL("open /dev/null");
	if ((e = err(timerfd_settime(nfd, 0, &good, NULL))) != EINVAL) FAIL("timerfd_settime(not a timerfd): errno %d, want EINVAL", e);
	struct itimerspec cur;
	if ((e = err(timerfd_gettime(nfd, &cur))) != EINVAL) FAIL("timerfd_gettime(not a timerfd): errno %d, want EINVAL", e);
	if ((e = err(timerfd_gettime(-1, &cur))) != EBADF) FAIL("timerfd_gettime(bad fd): errno %d, want EBADF", e);
	puts("OK");
	return 0;
}
