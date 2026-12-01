// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* Scheduling policies as Linux: a child inherits its parent's nice and policy;
 * SCHED_BATCH and SCHED_IDLE are accepted (priority range 0..0, as for
 * SCHED_DEADLINE); SCHED_RESET_ON_FORK is reported back and makes a child of a
 * real-time task start normal at priority 0; a negative pid or a missing param
 * is EINVAL, an unknown pid ESRCH. Ranix started every child at nice 0, refused
 * BATCH and IDLE, and ignored the reset flag and bad pids (LTP sched_*). The
 * real-time part needs root. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)
#ifndef SCHED_RESET_ON_FORK
#define SCHED_RESET_ON_FORK 0x40000000
#endif

/* the raw calls: libc wrappers may not pass everything through */
static long setsch(pid_t p, int pol, struct sched_param *sp) { return syscall(SYS_sched_setscheduler, p, pol, sp); }
static long getsch(pid_t p) { return syscall(SYS_sched_getscheduler, p); }
static long getpar(pid_t p, struct sched_param *sp) { return syscall(SYS_sched_getparam, p, sp); }

static int child_reports(int *policy, int *prio, int *nice)
{
	int fd[2];
	if (pipe(fd)) return -1;
	pid_t c = fork();
	if (c == 0) {
		struct sched_param sp = { 0 };
		getpar(0, &sp);
		errno = 0;
		int v[3] = { (int)getsch(0), sp.sched_priority, getpriority(PRIO_PROCESS, 0) };
		_exit(write(fd[1], v, sizeof v) == sizeof v ? 0 : 1);
	}
	int v[3];
	ssize_t n = read(fd[0], v, sizeof v);
	waitpid(c, NULL, 0);
	close(fd[0]); close(fd[1]);
	if (n != sizeof v) return -1;
	*policy = v[0]; *prio = v[1]; *nice = v[2];
	return 0;
}

int main(void)
{
	struct sched_param zero = { 0 }, ten = { 10 }, sp;
	int pol, prio, nc;
	if (setpriority(PRIO_PROCESS, 0, 5)) FAIL("nice 5");
	if (child_reports(&pol, &prio, &nc) || nc != 5) FAIL("child nice %d, want the parent's 5", nc);
	if (setsch(0, SCHED_BATCH, &zero) || getsch(0) != SCHED_BATCH) FAIL("SCHED_BATCH: errno %d, policy %ld", errno, getsch(0));
	if (child_reports(&pol, &prio, &nc) || pol != SCHED_BATCH) FAIL("child policy %d, want BATCH", pol);
	if (setsch(0, SCHED_BATCH, &ten) != -1 || errno != EINVAL) FAIL("BATCH with priority 10: errno %d", errno);
	if (setsch(0, SCHED_OTHER, &zero)) FAIL("back to OTHER");
	{   /* SCHED_IDLE, in a child: leaving it takes the privilege to raise priority */
		pid_t c = fork();
		if (c == 0) {
			if (setsch(0, SCHED_IDLE, &zero) || getsch(0) != SCHED_IDLE) _exit(1);
			long r = setsch(0, SCHED_OTHER, &zero);
			if (geteuid() == 0 ? r != 0 : (r != -1 || errno != EPERM)) _exit(2);
			_exit(0);
		}
		int st;
		waitpid(c, &st, 0);
		if (!WIFEXITED(st) || WEXITSTATUS(st)) FAIL("SCHED_IDLE: step %d", WEXITSTATUS(st));
	}
	if (sched_get_priority_max(SCHED_BATCH) != 0 || sched_get_priority_min(SCHED_IDLE) != 0 || sched_get_priority_max(6) != 0) FAIL("priority range of BATCH/IDLE/DEADLINE");
	if (setsch(-1, SCHED_OTHER, &zero) != -1 || errno != EINVAL) FAIL("setscheduler pid -1: errno %d", errno);
	if (setsch(0, SCHED_OTHER, NULL) != -1 || errno != EINVAL) FAIL("setscheduler NULL param: errno %d", errno);
	if (getpar(-1, &sp) != -1 || errno != EINVAL) FAIL("getparam pid -1: errno %d", errno);
	if (getpar(0, NULL) != -1 || errno != EINVAL) FAIL("getparam NULL: errno %d", errno);
	struct timespec ts;
	if (syscall(SYS_sched_rr_get_interval, -1, &ts) != -1 || errno != EINVAL) FAIL("rr_get_interval -1: errno %d", errno);
	if (syscall(SYS_sched_rr_get_interval, 4194000, &ts) != -1 || errno != ESRCH) FAIL("rr_get_interval unknown: errno %d", errno);
	if (geteuid() == 0) {
		if (setsch(0, SCHED_FIFO | SCHED_RESET_ON_FORK, &ten)) FAIL("FIFO|RESET: errno %d", errno);
		if (getsch(0) != (SCHED_FIFO | SCHED_RESET_ON_FORK)) FAIL("getscheduler %lx", getsch(0));
		if (syscall(SYS_sched_rr_get_interval, 0, &ts) || ts.tv_sec || ts.tv_nsec) FAIL("FIFO slice not 0");
		int r = child_reports(&pol, &prio, &nc);
		setsch(0, SCHED_OTHER, &zero);
		if (r || pol != SCHED_OTHER || prio != 0) FAIL("child of a reset FIFO task: policy %d prio %d", pol, prio);
		if (nc != 0) FAIL("reset child of a real-time task: nice %d, want 0", nc);
		if (setsch(0, SCHED_FIFO, &ten)) FAIL("FIFO");
		r = child_reports(&pol, &prio, &nc);
		setsch(0, SCHED_OTHER, &zero);
		if (r || pol != SCHED_FIFO || prio != 10) FAIL("child of a FIFO task: policy %d prio %d", pol, prio);
	}
	puts("OK");
	return 0;
}
