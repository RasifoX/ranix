/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* sched_setaffinity and sched_getaffinity on one thread from many threads at
 * once leave the kernel heap intact. As nobody: two threads keep setting the
 * target's mask to {cpu0}, two to every CPU, one keeps reading it, for a few
 * seconds while the target spins. The heap's bad-free counter (/proc/vmstat
 * kfree_bad, absent on Linux) must not move, and the target must end with a
 * mask getaffinity can read back. */
#define _GNU_SOURCE
#include <errno.h>
#include <grp.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#define NOBODY 65534
#define SECONDS 6

static volatile int stop, target_stop;
static volatile pid_t ttid;

static long kfree_bad(void)
{
	static char b[16384];
	int fd = open("/proc/vmstat", O_RDONLY);
	if (fd < 0) return -1;
	ssize_t n = read(fd, b, sizeof b - 1);
	close(fd);
	if (n <= 0) return -1;
	b[n] = 0;
	char *p = strstr(b, "kfree_bad ");
	return p ? atol(p + 10) : -1;
}

static void *target(void *x)
{
	(void)x;
	ttid = syscall(SYS_gettid);
	while (!target_stop) sched_yield();
	return 0;
}

static void *setter(void *x)
{
	cpu_set_t m;
	CPU_ZERO(&m);
	if (x) { for (int i = 0; i < 64; i++) CPU_SET(i, &m); } else CPU_SET(0, &m);
	while (!stop) sched_setaffinity(ttid, sizeof m, &m);
	return 0;
}

static void *getter(void *x)
{
	(void)x;
	cpu_set_t m;
	while (!stop) sched_getaffinity(ttid, sizeof m, &m);
	return 0;
}

static int race(void)
{
	if (setgroups(0, NULL) || setgid(NOBODY) || setuid(NOBODY)) return 2;
	pthread_t t, s[4], g;
	pthread_create(&t, 0, target, 0);
	while (!ttid) sched_yield();
	for (int i = 0; i < 4; i++) pthread_create(&s[i], 0, setter, (void *)(long)(i & 1));
	pthread_create(&g, 0, getter, 0);
	sleep(SECONDS);
	stop = 1;
	for (int i = 0; i < 4; i++) pthread_join(s[i], 0);
	pthread_join(g, 0);
	cpu_set_t m;
	CPU_ZERO(&m);
	int bad = sched_getaffinity(ttid, sizeof m, &m) < 0 || CPU_COUNT(&m) < 1;
	target_stop = 1;
	pthread_join(t, 0);
	return bad ? 3 : 0;
}

int main(void)
{
	if (getuid() != 0) { printf("SKIP needs root\n"); return 0; }
	long before = kfree_bad();
	pid_t c = fork();
	if (c == 0) _exit(race());
	int st;
	if (waitpid(c, &st, 0) < 0) { printf("FAIL waitpid errno=%d\n", errno); return 1; }
	if (!WIFEXITED(st) || WEXITSTATUS(st)) {
		printf("FAIL child status=%x\n", st);
		return 1;
	}
	long after = kfree_bad();
	if (after > before) { printf("FAIL kfree_bad %ld->%ld\n", before, after); return 1; }
	printf("OK\n");
	return 0;
}
