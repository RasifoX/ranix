/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* kcmp(2) and pidfd_getfd(2) asked about a process that is exiting: an answer or
 * an error, and the file they looked at is the one the process had. */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif
#ifndef SYS_pidfd_getfd
#define SYS_pidfd_getfd 438
#endif

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

/* asks about whoever *who is, until end; 1: a wrong answer */
static int ask(volatile pid_t *who, double end)
{
	long same = 0, me = getpid();
	while (now() < end) {
		pid_t p = *who;
		if (p <= 0) continue;
		long r = syscall(SYS_kcmp, me, p, 0, 0, 0);
		if (r == 0) same++;
		else if (r != -1 || (errno != ESRCH && errno != EBADF && errno != EPERM)) { printf("FAIL: kcmp %ld errno %d\n", r, errno); return 1; }
		int pf = (int)syscall(SYS_pidfd_open, p, 0);
		if (pf < 0) continue;
		int fd = (int)syscall(SYS_pidfd_getfd, pf, 0, 0);
		if (fd >= 0) close(fd);
		else if (errno != ESRCH && errno != EBADF && errno != EPERM) { printf("FAIL: pidfd_getfd errno %d\n", errno); return 1; }
		close(pf);
	}
	if (!same) printf("FAIL: never seen alive\n");
	return !same;
}

int main(void)
{
	volatile pid_t *who = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	double end = now() + 4;
	pid_t kid[3];
	int bad = 0, st;
	close(0);
	if (open("/dev/null", O_RDONLY) != 0) { printf("FAIL: fd 0\n"); return 1; }
	for (int i = 0; i < 3; i++) if (!(kid[i] = fork())) { int r = ask(who, end); fflush(stdout); _exit(r); }
	while (now() < end) {
		pid_t p = fork();
		if (!p) _exit(0);
		*who = p;
		if (p > 0) waitpid(p, NULL, 0);
	}
	for (int i = 0; i < 3; i++) { waitpid(kid[i], &st, 0); if (st) bad = 1; }
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
