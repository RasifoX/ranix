/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* CLOCK_MONOTONIC_RAW comes from the vDSO as CLOCK_MONOTONIC does: both are read
 * with the system call refused by a filter. Profilers and game timers (Wine's
 * QueryPerformanceCounter) read it thousands of times a frame. Where the CPU's
 * counter cannot be used, neither is served and there is nothing to test. */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <stdio.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static long long ns(const struct timespec *t) { return t->tv_sec * 1000000000LL + t->tv_nsec; }

/* 0 OK, 1 failed, 2 no clock is served */
static int check(void)
{
	struct sock_filter f[] = {
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 0),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_clock_gettime, 0, 1),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EOVERFLOW),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
	};
	struct sock_fprog prog = { sizeof f / sizeof *f, f };
	struct timespec before, a, b, m;
	syscall(SYS_clock_gettime, CLOCK_MONOTONIC_RAW, &before);
	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) || prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog)) { printf("FAIL filter: errno %d\n", errno); return 1; }
	if (syscall(SYS_clock_gettime, CLOCK_MONOTONIC_RAW, &a) == 0) { puts("FAIL the filter lets the call through"); return 1; }
	if (clock_gettime(CLOCK_MONOTONIC, &m)) return 2;
	if (clock_gettime(CLOCK_MONOTONIC_RAW, &a)) { puts("FAIL CLOCK_MONOTONIC_RAW takes a system call"); return 1; }
	if (ns(&a) < ns(&before) || ns(&a) - ns(&before) > 2000000000LL) { printf("FAIL %lld ns after what the system call said\n", ns(&a) - ns(&before)); return 1; }
	for (int i = 0; i < 200000; i++, a = b)
		if (clock_gettime(CLOCK_MONOTONIC_RAW, &b) || ns(&b) < ns(&a)) { puts("FAIL backwards"); return 1; }
	return 0;
}

int main(void)
{
	int st = 0;
	setvbuf(stdout, NULL, _IONBF, 0);
	/* the counter may be trusted only some time after the boot */
	for (int i = 0; i < 40; i++, usleep(100000)) {
		pid_t c = fork();
		if (c == 0) _exit(check());
		waitpid(c, &st, 0);
		if (st != 2 << 8) break;
	}
	puts(st == 0 ? "OK" : st == 2 << 8 ? "OK (no clock is served without a system call here)" : "FAIL");
	return st != 0 && st != 2 << 8;
}
