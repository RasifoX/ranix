// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* RLIMIT_RTPRIO and RLIMIT_NICE let an unprivileged task raise its priority
 * as far as they say, as Linux (audio servers get real-time this way), and
 * both are 0 by default. Ranix ignored them: only CAP_SYS_NICE could, and
 * /proc/PID/limits said unlimited. Run as root: each case in a child that
 * sets the limits, drops to nobody and tries. sched_setscheduler is called
 * raw (musl's wrapper is a stub). OK. */
#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); fflush(stdout); return 1; } while (0)

static long setsched(int policy, int prio)
{
	struct sched_param sp = { prio };
	return syscall(SYS_sched_setscheduler, 0, policy, &sp) ? -errno : 0;
}

static int drop(int rtprio, int nicelim)
{
	struct rlimit r = { (rlim_t)rtprio, (rlim_t)rtprio };
	if (setrlimit(RLIMIT_RTPRIO, &r)) return -1;
	r.rlim_cur = r.rlim_max = (rlim_t)nicelim;
	if (setrlimit(RLIMIT_NICE, &r)) return -1;
	return setgid(65534) || setuid(65534) ? -1 : 0;
}

static int case_rt(void)
{
	if (drop(10, 0)) FAIL("setup");
	long e;
	if ((e = setsched(SCHED_FIFO, 5))) FAIL("RLIMIT_RTPRIO 10: SCHED_FIFO 5 refused (%s)", strerror(-e));
	if (syscall(SYS_sched_getscheduler, 0) != SCHED_FIFO) FAIL("the policy did not become SCHED_FIFO");
	if ((e = setsched(SCHED_FIFO, 20)) != -EPERM) FAIL("RLIMIT_RTPRIO 10: SCHED_FIFO 20 gave %s, not EPERM", e ? strerror(-e) : "success");
	if ((e = setsched(SCHED_OTHER, 0))) FAIL("back to SCHED_OTHER: %s", strerror(-e));
	return 0;
}

static int case_nort(void)
{
	if (drop(0, 0)) FAIL("setup");
	long e = setsched(SCHED_FIFO, 1);
	if (e != -EPERM) FAIL("RLIMIT_RTPRIO 0: SCHED_FIFO 1 gave %s, not EPERM", e ? strerror(-e) : "success");
	if (setpriority(PRIO_PROCESS, 0, -1) == 0 || errno != EACCES) FAIL("RLIMIT_NICE 0: nice -1 not EACCES");
	return 0;
}

static int case_nice(void)
{
	if (drop(0, 25)) FAIL("setup");   /* 20 - nice <= 25: down to nice -5 */
	if (setpriority(PRIO_PROCESS, 0, -5)) FAIL("RLIMIT_NICE 25: nice -5 refused (%s)", strerror(errno));
	errno = 0;
	if (getpriority(PRIO_PROCESS, 0) != -5 || errno) FAIL("nice is not -5");
	if (setpriority(PRIO_PROCESS, 0, -6) == 0 || errno != EACCES) FAIL("RLIMIT_NICE 25: nice -6 not EACCES");
	return 0;
}

static int run(int (*f)(void))
{
	pid_t p = fork();
	if (p == 0) { int r = f(); fflush(stdout); _exit(r); }
	int st;
	return waitpid(p, &st, 0) == p && WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}

int main(void)
{
	if (getuid() != 0) FAIL("needs root (drops to nobody)");
	if (run(case_rt) || run(case_nort) || run(case_nice)) return 1;   /* the child said why */
	puts("OK");
	return 0;
}
