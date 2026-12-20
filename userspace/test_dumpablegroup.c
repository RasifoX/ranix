/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* PR_SET_DUMPABLE holds for the whole address space (Linux mm->flags), not
 * only for the thread that called it. As nobody: a thread T is started, then
 * the main thread sets dumpable 0. T must read 0 with PR_GET_DUMPABLE, a
 * same-uid sibling process must get EPERM from process_vm_readv on T's tid,
 * and a fork of the group keeps the value. Setting 1 again opens it for all.
 * The process lets any same-uid process trace it (PR_SET_PTRACER), so on a
 * Linux with Yama the result is still dumpable's. */
#define _GNU_SOURCE
#include <errno.h>
#include <grp.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>

#define NOBODY 65534

static volatile pid_t ttid;
static volatile int ask, tget = -1, stop;
static char mark[32] = "RANIX-DUMPABLE-MARK";

static void *thread_fn(void *x)
{
	(void)x;
	ttid = syscall(SYS_gettid);
	for (int seen = 0; !stop; usleep(1000))
		if (ask != seen) { seen = ask; tget = prctl(PR_GET_DUMPABLE, 0, 0, 0, 0); }
	return 0;
}

/* what the thread reads after the main thread's prctl */
static int thread_reads(void)
{
	tget = -1;
	ask++;
	while (tget < 0) usleep(1000);
	return tget;
}

/* 0: a same-uid process reads the thread's memory; else its errno */
static int sibling_reads(void)
{
	pid_t s = fork();
	if (s == 0) {
		char b[32] = "";
		struct iovec l = { b, sizeof b }, r = { mark, sizeof b };
		errno = 0;
		long n = syscall(SYS_process_vm_readv, ttid, &l, 1, &r, 1, 0);
		if (n >= 0) _exit(strcmp(b, mark) ? 98 : 0);
		_exit(errno ? errno : 99);
	}
	int st;
	if (waitpid(s, &st, 0) < 0 || !WIFEXITED(st)) return 97;
	return WEXITSTATUS(st);
}

static int forked_reads(void)
{
	pid_t c = fork();
	if (c == 0) _exit(prctl(PR_GET_DUMPABLE, 0, 0, 0, 0));
	int st;
	if (waitpid(c, &st, 0) < 0 || !WIFEXITED(st)) return -1;
	return WEXITSTATUS(st);
}

static int run(void)
{
	if (setgroups(0, NULL) || setgid(NOBODY) || setuid(NOBODY)) return 2;
	prctl(PR_SET_DUMPABLE, 1, 0, 0, 0);   /* setuid cleared it */
	/* Yama (ptrace_scope 1) lets only ancestors read; open it to any same-uid
	 * process, so only dumpable decides (EINVAL where there is no Yama) */
	prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
	pthread_t t;
	pthread_create(&t, 0, thread_fn, 0);
	while (!ttid) usleep(1000);
	int bad = 0, v;
	if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0)) { printf("FAIL set-0 errno=%d\n", errno); bad = 1; }
	if ((v = thread_reads()) != 0) { printf("FAIL thread sees dumpable %d after set 0\n", v); bad = 1; }
	if ((v = sibling_reads()) != EPERM) { printf("FAIL process_vm_readv on the thread: %d, want EPERM\n", v); bad = 1; }
	if ((v = forked_reads()) != 0) { printf("FAIL fork child dumpable %d, want 0\n", v); bad = 1; }
	if (prctl(PR_SET_DUMPABLE, 1, 0, 0, 0)) { printf("FAIL set-1 errno=%d\n", errno); bad = 1; }
	if ((v = thread_reads()) != 1) { printf("FAIL thread sees dumpable %d after set 1\n", v); bad = 1; }
	if ((v = sibling_reads()) != 0) { printf("FAIL process_vm_readv once dumpable: %d\n", v); bad = 1; }
	stop = 1;
	pthread_join(t, 0);
	return bad;
}

int main(void)
{
	if (getuid() != 0) { printf("SKIP needs root\n"); return 0; }
	pid_t c = fork();
	if (c == 0) { int r = run(); fflush(stdout); _exit(r); }
	int st;
	if (waitpid(c, &st, 0) < 0 || !WIFEXITED(st) || WEXITSTATUS(st)) {
		printf("FAIL status=%x\n", st);
		return 1;
	}
	printf("OK\n");
	return 0;
}
