/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The first process of a pid namespace, seen by the others in it. Run as root.
 *   A. reboot(2) by a member ends the namespace, not the machine: its first
 *      process, killed, and every other
 *   B. the same when the first process is one whose first thread has ended:
 *      its other thread still inherits orphans, a SIGKILL from inside does
 *      nothing to it, and reboot ends it
 *   C. 150 namespaces whose first process ends while two members call reboot
 *      and send it signals: each is gone at the end, and its first process is
 *      told once
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define FAIL(...) do { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } while (0)

/* what the members found, for the test outside */
struct seen { volatile int members, go, ppid, kill_ret, kill_errno, alive_after; };
static struct seen *seen;

static long end_ns(void)
{
	return syscall(SYS_reboot, 0xfee1dead, 0x28121969, RB_AUTOBOOT, NULL);
}

/* fork() whose child is number 1 of a pid namespace of its own */
static pid_t fork_ns(void)
{
	return (pid_t)syscall(SYS_clone, (long)(CLONE_NEWPID | SIGCHLD), 0L, 0L, 0L, 0L);
}

/* Everything of the namespace holds the pipe's write end: its end of file says they are all gone */
static int all_gone(int rd, int ms)
{
	struct pollfd p = { .fd = rd, .events = POLLIN };
	char c;
	return poll(&p, 1, ms) == 1 && read(rd, &c, 1) == 0;
}

static void check_ended(const char *what, pid_t init, int rd)
{
	int st = 0;
	if (!all_gone(rd, 5000)) FAIL("%s: somebody of the namespace is still there after 5 s", what);
	if (waitpid(init, &st, 0) != init) FAIL("%s: wait for its first process: %s", what, strerror(errno));
	else if (!WIFSIGNALED(st)) FAIL("%s: its first process ended with status %#x, not by a signal", what, st);
}

static void a_member_ends_it(void)
{
	int p[2];
	if (pipe(p)) { FAIL("A: pipe"); return; }
	pid_t init = fork_ns();
	if (init == 0) {
		close(p[0]);
		for (int i = 0; i < 3; i++)
			if (fork() == 0) {
				usleep(20000);
				if (i == 2) end_ns();
				for (;;) pause();
			}
		for (;;) pause();
	}
	close(p[1]);
	if (init < 0) FAIL("A: no pid namespace: %s", strerror(errno));
	else check_ended("A", init, p[0]);
	close(p[0]);
}

static void *second_thread(void *a)
{
	(void)a;
	usleep(20000);             /* the first thread is gone */
	if (fork() == 0) {         /* a member, whose child outlives it */
		if (fork() == 0) {
			while (getppid() != 1 && seen->go++ < 2000) usleep(1000);
			seen->ppid = getppid();
			seen->kill_ret = kill(1, SIGKILL);
			seen->kill_errno = errno;
			usleep(50000);
			seen->alive_after = 1;
			end_ns();
			for (;;) pause();
		}
		_exit(0);
	}
	for (;;) pause();
	return NULL;
}

static void first_thread_gone(void)
{
	int p[2];
	memset(seen, 0, sizeof(*seen));
	if (pipe(p)) { FAIL("B: pipe"); return; }
	pid_t init = fork_ns();
	if (init == 0) {
		pthread_t t;
		close(p[0]);
		if (pthread_create(&t, NULL, second_thread, NULL)) _exit(3);
		syscall(SYS_exit, 0);  /* this thread only */
	}
	close(p[1]);
	if (init < 0) { FAIL("B: no pid namespace: %s", strerror(errno)); close(p[0]); return; }
	check_ended("B", init, p[0]);
	if (seen->ppid != 1) FAIL("B: an orphan's parent is %d, want 1", seen->ppid);
	if (!seen->alive_after) FAIL("B: a SIGKILL from inside ended it (kill: %d, %s)", seen->kill_ret, strerror(seen->kill_errno));
	close(p[0]);
}

static void ends_at_once(void)
{
	for (int i = 0; i < 150 && !fails; i++) {
		int p[2], st;
		memset(seen, 0, sizeof(*seen));
		if (pipe(p)) { FAIL("C: pipe"); return; }
		pid_t init = fork_ns();
		if (init == 0) {
			close(p[0]);
			for (int m = 0; m < 2; m++)
				if (fork() == 0) {
					__atomic_add_fetch(&seen->members, 1, __ATOMIC_SEQ_CST);
					while (!seen->go) sched_yield();
					for (int k = 0; k < 50; k++) { if (m) kill(1, k & 1 ? SIGKILL : SIGTERM); else end_ns(); }
					for (;;) pause();
				}
			while (seen->members < 2) sched_yield();
			seen->go = 1;
			for (volatile int spin = 0; spin < i * 100; spin++) {}
			_exit(0);
		}
		close(p[1]);
		if (init < 0) { FAIL("C: no pid namespace: %s", strerror(errno)); close(p[0]); return; }
		if (waitpid(init, &st, 0) != init) FAIL("C: round %d: wait: %s", i, strerror(errno));
		else if (!WIFSIGNALED(st) && !(WIFEXITED(st) && WEXITSTATUS(st) == 0)) FAIL("C: round %d: status %#x", i, st);
		if (!all_gone(p[0], 5000)) FAIL("C: round %d: a member outlived the namespace", i);
		if (waitpid(init, &st, WNOHANG) != -1) FAIL("C: round %d: its first process was told twice", i);
		close(p[0]);
	}
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	seen = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (seen == MAP_FAILED) { puts("FAIL"); return 1; }
	alarm(60);
	a_member_ends_it();
	first_thread_gone();
	ends_at_once();
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
