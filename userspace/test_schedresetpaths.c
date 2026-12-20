/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* SCHED_RESET_ON_FORK, once set, is dropped only with CAP_SYS_NICE, on every
 * path that sets a policy: sched_setscheduler, sched_setattr with a normal
 * policy and with a real-time one (Linux __sched_setscheduler). Keeping the
 * flag stays allowed. Raw syscalls: musl's wrappers answer ENOSYS. */
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#define NOBODY 65534
#define RESET_ON_FORK 0x40000000
struct attr { uint32_t size, policy; uint64_t flags; int32_t nice; uint32_t prio; uint64_t rt, dl, per; };

static long set_attr(int policy, int prio, int keep)
{
	struct attr a;
	memset(&a, 0, sizeof a);
	a.size = 48; a.policy = (uint32_t)policy; a.prio = (uint32_t)prio; a.flags = keep ? 1 : 0;
	return syscall(SYS_sched_setattr, 0, &a, 0);
}

int main(void)
{
	struct sched_param sp = { .sched_priority = 10 };
	struct rlimit rl = { 20, 20 };   /* real-time allowed up to 20 without the capability */
	if (setrlimit(RLIMIT_RTPRIO, &rl)) { printf("FAIL rlimit errno=%d\n", errno); return 1; }
	if (syscall(SYS_sched_setscheduler, 0, SCHED_FIFO | RESET_ON_FORK, &sp)) { printf("FAIL set errno=%d\n", errno); return 1; }
	if (setresuid(NOBODY, NOBODY, NOBODY)) { printf("FAIL setresuid errno=%d\n", errno); return 1; }
	struct { const char *name; long r; } c[3];
	errno = 0; c[0].name = "setscheduler"; c[0].r = syscall(SYS_sched_setscheduler, 0, SCHED_FIFO, &sp); if (c[0].r) c[0].r = -errno;
	errno = 0; c[1].name = "setattr-rt";   c[1].r = set_attr(SCHED_FIFO, 10, 0); if (c[1].r) c[1].r = -errno;
	errno = 0; c[2].name = "setattr-normal"; c[2].r = set_attr(SCHED_OTHER, 0, 0); if (c[2].r) c[2].r = -errno;
	int bad = 0;
	for (int i = 0; i < 3; i++)
		if (c[i].r != -EPERM) { printf("FAIL %s dropped the flag r=%ld\n", c[i].name, c[i].r); bad++; }
	if (set_attr(SCHED_FIFO, 5, 1)) { printf("FAIL keep-flag errno=%d\n", errno); bad++; }
	long pol = syscall(SYS_sched_getscheduler, 0);
	if (!(pol & RESET_ON_FORK)) { printf("FAIL flag gone pol=%lx\n", pol); bad++; }
	pid_t g = fork();
	if (g == 0) _exit((syscall(SYS_sched_getscheduler, 0) & ~RESET_ON_FORK) == SCHED_OTHER ? 0 : 1);
	int st = 0;
	waitpid(g, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { printf("FAIL child kept the real-time policy\n"); bad++; }
	if (!bad) printf("OK\n");
	return bad != 0;
}
