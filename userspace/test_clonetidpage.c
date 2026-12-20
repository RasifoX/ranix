/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* clone's CLONE_PARENT_SETTID and CLONE_CHILD_SETTID words may sit in pages
 * not yet faulted in: anonymous memory never touched and a shared file page.
 * Both get the new thread's tid before it runs, and writing them is an
 * ordinary page fault: the log shows no user page touched under a spinlock. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/syscall.h>

#define PG 4096
#define ROUNDS 16
static char stk[ROUNDS][16384];
static volatile int done[ROUNDS];
static volatile pid_t seen[ROUNDS];
static pid_t *ctid_of[ROUNDS];

static int th(void *a)
{
	int i = (int)(intptr_t)a;
	seen[i] = *ctid_of[i];   /* written before this thread ran */
	done[i] = 1;
	return 0;
}

static int log_has(const char *what)
{
	int fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
	if (fd < 0) return -1;
	char b[2048];
	ssize_t n;
	int hit = 0;
	while ((n = read(fd, b, sizeof b - 1)) > 0 || (n < 0 && errno == EPIPE)) {
		if (n <= 0) continue;
		b[n] = 0;
		if (strstr(b, what)) hit++;
	}
	close(fd);
	return hit;
}

int main(void)
{
	int before = log_has("under a spinlock");
	int fd = open("/tmp/clonetidpage", O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd < 0 || ftruncate(fd, ROUNDS * PG)) { printf("FAIL file errno=%d\n", errno); return 1; }
	char *anon = mmap(NULL, ROUNDS * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	char *file = mmap(NULL, ROUNDS * PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (anon == MAP_FAILED || file == MAP_FAILED) { printf("FAIL mmap errno=%d\n", errno); return 1; }
	int flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM |
	            CLONE_PARENT_SETTID | CLONE_CHILD_SETTID;
	for (int i = 0; i < ROUNDS; i++) {
		/* even rounds: parent word anonymous, child word in the file; odd: the other way */
		pid_t *pt = (pid_t *)((i & 1 ? file : anon) + i * PG);
		pid_t *ct = (pid_t *)((i & 1 ? anon : file) + i * PG + 64);
		ctid_of[i] = ct;
		int r = clone(th, stk[i] + sizeof stk[i], flags, (void *)(intptr_t)i, pt, NULL, ct);
		if (r <= 0) { printf("FAIL clone %d errno=%d\n", i, errno); return 1; }
		for (int w = 0; w < 5000 && !done[i]; w++) usleep(1000);
		if (!done[i]) { printf("FAIL thread %d did not run\n", i); return 1; }
		if (*pt != r || seen[i] != r) { printf("FAIL round %d tid=%d parent-word=%d child-saw=%d\n", i, r, *pt, seen[i]); return 1; }
	}
	unlink("/tmp/clonetidpage");
	int after = log_has("under a spinlock");
	if (before >= 0 && after > before) { printf("FAIL %d new lock report(s) in the log\n", after - before); return 1; }
	printf("OK\n");
	return 0;
}
