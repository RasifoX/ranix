/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A signal the kernel sends to a process whose first thread has ended reaches
 * the thread that is left:
 *   A. RLIMIT_CPU's soft limit: SIGXCPU ends a process that spins past it
 *   B. its hard limit: SIGKILL ends one that ignores SIGXCPU
 *   C. O_ASYNC: the pipe's owner (F_SETOWN) gets SIGIO
 *   D. F_NOTIFY: who watches the directory gets SIGIO
 *   E. an owner that is one thread (F_OWNER_TID) gets it in that thread, though
 *      the first one is there
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef F_SETOWN_EX
#define F_SETOWN_EX 15
#endif
struct owner_ex { int type; int pid; };

static volatile int heard, heard_by;
static int fails;
#define FAIL(...) do { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } while (0)

static void on_io(int sig) { (void)sig; heard_by = (int)syscall(SYS_gettid); heard = 1; }

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static int wait_heard(void)
{
	for (int i = 0; i < 2000 && !heard; i++) usleep(1000);
	return heard;
}

static void *spin(void *a) { (void)a; for (volatile unsigned long i = 0;; i++) {} return NULL; }

static void *pipe_owner(void *a)
{
	int p[2];
	(void)a;
	usleep(20000);                 /* the first thread is gone */
	if (pipe(p) || fcntl(p[0], F_SETOWN, getpid()) || fcntl(p[0], F_SETFL, O_ASYNC)) _exit(2);
	if (write(p[1], "x", 1) != 1) _exit(3);
	_exit(wait_heard() ? 0 : 1);
}

static void *dir_watcher(void *a)
{
	char d[] = "/tmp/firstgoneXXXXXX", f[64];
	(void)a;
	usleep(20000);
	int fd = mkdtemp(d) ? open(d, O_RDONLY | O_DIRECTORY) : -1;
	if (fd < 0 || fcntl(fd, F_NOTIFY, DN_CREATE)) _exit(2);
	snprintf(f, sizeof(f), "%s/new", d);
	close(open(f, O_CREAT | O_WRONLY, 0600));
	int r = wait_heard();
	unlink(f);
	rmdir(d);
	_exit(r ? 0 : 1);
}

static void *thread_owner(void *a)
{
	struct owner_ex ex = { 0 /* F_OWNER_TID */, (int)syscall(SYS_gettid) };
	int p[2];
	(void)a;
	if (pipe(p) || fcntl(p[0], F_SETOWN_EX, &ex) || fcntl(p[0], F_SETFL, O_ASYNC)) _exit(2);
	if (write(p[1], "x", 1) != 1) _exit(3);
	_exit(!wait_heard() ? 1 : heard_by == ex.pid ? 0 : 4);
}

/* a process that runs fn in its second thread, its first one ended (or, keep, asleep) */
static pid_t start(void *(*fn)(void *), int keep, int cpu, int ignore)
{
	pid_t c = fork();
	if (c) return c;
	pthread_t t;
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_io;
	sigaction(SIGIO, &sa, NULL);
	if (ignore) signal(SIGXCPU, SIG_IGN);
	if (cpu) {
		struct rlimit r = { 1, 2 }, nocore = { 0, 0 };
		setrlimit(RLIMIT_CORE, &nocore);
		if (setrlimit(RLIMIT_CPU, &r)) _exit(5);
	}
	if (pthread_create(&t, NULL, fn, NULL)) _exit(6);
	while (keep) pause();
	syscall(SYS_exit, 0);
	return -1;
}

static void check(const char *what, pid_t c, int want_sig, double until)
{
	int st = 0;
	pid_t r;
	while ((r = waitpid(c, &st, WNOHANG)) == 0 && now() < until) usleep(5000);
	if (r == 0) {
		FAIL("%s: still running", what);
		kill(c, SIGKILL);
		waitpid(c, &st, 0);
	} else if (want_sig ? !WIFSIGNALED(st) || WTERMSIG(st) != want_sig : !WIFEXITED(st) || WEXITSTATUS(st)) {
		FAIL("%s: status %#x", what, st);
	}
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	double t = now();
	pid_t a = start(spin, 0, 1, 0), b = start(spin, 0, 1, 1), c = start(pipe_owner, 0, 0, 0);
	pid_t d = start(dir_watcher, 0, 0, 0), e = start(thread_owner, 1, 0, 0);
	check("C: SIGIO to a pipe's owner", c, 0, t + 10);
	check("D: SIGIO to a directory's watcher", d, 0, t + 10);
	check("E: SIGIO to one thread", e, 0, t + 10);
	check("A: past the soft CPU limit", a, SIGXCPU, t + 15);
	check("B: past the hard CPU limit", b, SIGKILL, t + 15);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
