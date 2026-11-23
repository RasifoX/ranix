/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The main thread's stack grows to RLIMIT_STACK, as on Linux (8 MB by
 * default). It stopped at a fixed 1 MB (a read-only guard page under it), so
 * deep recursion died with SIGSEGV where Linux has room: CPython's
 * test_recursive_repr crashed the interpreter instead of raising
 * RecursionError. Checks: the default soft limit is 8 MB; 6 MB of recursion
 * runs; with the limit set to 2 MB, 4 MB of recursion is SIGSEGV (the limit is
 * still a limit). Prints OK. */
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

static int __attribute__((noinline)) depth(int n, int kb)
{
	volatile char buf[1000];
	memset((char *)buf, n, sizeof buf);
	if (n >= kb) return buf[3];
	return depth(n + 1, kb) + buf[5];
}

static int run(long limit, int kb)
{
	pid_t c = fork();
	if (c == 0) {
		if (limit) {
			struct rlimit r = { (rlim_t)limit, RLIM_INFINITY };
			setrlimit(RLIMIT_STACK, &r);
		}
		depth(0, kb);
		_exit(0);
	}
	int st = 0;
	waitpid(c, &st, 0);
	return WIFSIGNALED(st) ? WTERMSIG(st) : 0;
}

int main(void)
{
	struct rlimit r;
	getrlimit(RLIMIT_STACK, &r);
	if (r.rlim_cur != 8UL << 20) { printf("FAIL default soft limit %lld, not 8 MB\n", (long long)r.rlim_cur); return 1; }
	int s = run(0, 6 * 1024);
	if (s) { printf("FAIL 6 MB of recursion: signal %d\n", s); return 1; }
	s = run(2L << 20, 4 * 1024);
	if (s != SIGSEGV) { printf("FAIL 4 MB under a 2 MB limit: signal %d\n", s); return 1; }
	puts("OK");
	return 0;
}
