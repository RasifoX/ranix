/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Resource limits (getrlimit/setrlimit/prlimit64). The numbers are Linux's, the
 * ABI's own where it has them (asm/resource.h: mips numbers five differently).
 * Limits belong to the thread group: every thread holds the same copy, a change
 * is written to all of them (rlimit_store_group), a new thread copies its
 * creator's (copy_creds), so a thread cannot step around a limit its group set. */
#ifndef KERNEL_RLIMIT_H
#define KERNEL_RLIMIT_H
#include <uapi/types.h>

#include <asm/resource.h>

#define RLIMIT_STACK   3
#define RLIMIT_CORE    4
#ifndef RLIMIT_RSS
#define RLIMIT_RSS     5
#endif
#ifndef RLIMIT_CPU
#define RLIMIT_CPU     0   /* CPU seconds: SIGXCPU past the soft limit, SIGKILL at the hard */
#endif
#ifndef RLIMIT_FSIZE
#define RLIMIT_FSIZE   1   /* bytes a file may grow to: writes cut, then SIGXFSZ and EFBIG */
#endif
#ifndef RLIMIT_NPROC
#define RLIMIT_NPROC   6
#endif
/* no limit, in the two longs of getrlimit and setrlimit (mips has a smaller one) */
#ifndef ARCH_RLIM_INFINITY
#define ARCH_RLIM_INFINITY (~0UL)
#endif
/* /proc/sys/fs/nr_open: the most RLIMIT_NOFILE's hard limit may be (Linux's 1048576) */
extern int fs_nr_open;

#ifndef RLIMIT_NOFILE
#define RLIMIT_NOFILE  7
#endif
#ifndef RLIMIT_MEMLOCK
#define RLIMIT_MEMLOCK 8
#endif
#ifndef RLIMIT_AS
#define RLIMIT_AS      9
#endif
#ifndef RLIMIT_SIGPENDING
#define RLIMIT_SIGPENDING 11   /* queued signals: the same number on every ABI */
#endif
#define RLIM_NLIMITS   16
#define RLIM_INFINITY  ((uint64_t)-1)

/* the main thread's stack: Linux's default soft limit, the hard one infinite */
#define RLIMIT_STACK_DEFAULT (8ULL << 20)
/* a growing stack keeps this much free below it: Linux's stack_guard_gap */
#define STACK_GUARD_GAP      (1ULL << 20)

struct process;
/* copy p's limits to every other thread of its group (under the scheduler lock) */
void rlimit_store_group(struct process *p);
/* a task's limit as getrlimit would give it (seeded on first use): /proc/PID/limits */
void rlimit_get(struct process *p, int res, uint64_t *cur, uint64_t *max);
/* what the limits let a task do without CAP_SYS_NICE, as Linux: a nice down to
 * 20 - RLIMIT_NICE (can_nice), and a real-time priority up to RLIMIT_RTPRIO,
 * switching to a real-time policy only when that is not 0 (__sched_setscheduler) */
int rlimit_nice_ok(struct process *p, int nice);
int rlimit_rt_ok(struct process *p, int policy, int prio);
#ifndef RLIMIT_NICE
#define RLIMIT_NICE    13
#endif
#ifndef RLIMIT_RTPRIO
#define RLIMIT_RTPRIO  14
#endif
#define RLIMIT_MEMLOCK_DEFAULT (8ULL << 20)   /* Linux MLOCK_LIMIT since 5.16 */
#ifndef RLIMIT_MSGQUEUE
#define RLIMIT_MSGQUEUE 12
#endif
#define RLIMIT_MSGQUEUE_DEFAULT 819200ULL     /* Linux MQ_BYTES_MAX */
#endif
