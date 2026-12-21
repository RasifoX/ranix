/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A futex word whose page comes and goes is read correctly and without the
 * kernel taking a page fault under its futex lock, as Linux reads it under the
 * bucket lock with faults off and faults it in outside. One thread drops the
 * page holding the words (MADV_DONTNEED, so it is a fresh zero page on the next
 * touch) over and over while others call FUTEX_WAIT, FUTEX_WAIT_BITSET,
 * FUTEX_CMP_REQUEUE and futex_waitv on words in it: every call must answer as
 * for a word that reads 0 (EAGAIN, or 0 requeued), never EFAULT. Then a real
 * wait on a dropped page sleeps and is woken. The kernel log must not report a
 * user page touched under a spinlock (read from /dev/kmsg when it is there). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS_futex_waitv
#define SYS_futex_waitv 449
#endif
#ifndef FUTEX_32
#define FUTEX_32 2
#endif
struct waitv { uint64_t val, uaddr; uint32_t flags, reserved; };

static uint32_t *page;
static volatile int stop;
static volatile long bad, calls;
static char why[128];

static long fx(uint32_t *u, int op, uint32_t v, void *t, uint32_t *u2, uint32_t v3)
{
	return syscall(SYS_futex, u, op, v, t, u2, v3);
}

static void note(const char *what, long r, int e)
{
	if (!bad) snprintf(why, sizeof why, "%s returned %ld errno %d", what, r, e);
	__atomic_add_fetch(&bad, 1, __ATOMIC_RELAXED);
}

static void *dropper(void *a)
{
	(void)a;
	while (!stop) madvise(page, 4096, MADV_DONTNEED);
	return NULL;
}

static void *caller(void *a)
{
	int k = (int)(intptr_t)a;
	struct timespec z = { 0, 0 };
	while (!stop) {
		long r;
		switch (k) {
		case 0:
			r = fx(&page[0], FUTEX_WAIT_PRIVATE, 1, &z, NULL, 0);
			if (r != -1 || errno != EAGAIN) note("FUTEX_WAIT", r, errno);
			break;
		case 1:
			r = fx(&page[1], FUTEX_WAIT_BITSET_PRIVATE, 1, NULL, NULL, FUTEX_BITSET_MATCH_ANY);
			if (r != -1 || errno != EAGAIN) note("FUTEX_WAIT_BITSET", r, errno);
			break;
		case 2:
			r = fx(&page[2], FUTEX_CMP_REQUEUE_PRIVATE, 1, (void *)1, &page[3], 0);
			if (r != 0) note("FUTEX_CMP_REQUEUE", r, errno);
			r = fx(&page[2], FUTEX_CMP_REQUEUE_PRIVATE, 1, (void *)1, &page[3], 1);
			if (r != -1 || errno != EAGAIN) note("FUTEX_CMP_REQUEUE mismatch", r, errno);
			break;
		default: {
			struct waitv w[2] = { { 0, (uintptr_t)&page[4], FUTEX_32 | FUTEX_PRIVATE_FLAG, 0 },
			                      { 1, (uintptr_t)&page[5], FUTEX_32 | FUTEX_PRIVATE_FLAG, 0 } };
			struct timespec now;
			clock_gettime(CLOCK_MONOTONIC, &now);
			r = syscall(SYS_futex_waitv, w, 2, 0, &now, CLOCK_MONOTONIC);
			if (r == -1 && errno == ENOSYS) break;
			if (r != -1 || errno != EAGAIN) note("futex_waitv", r, errno);
		}
		}
		__atomic_add_fetch(&calls, 1, __ATOMIC_RELAXED);
	}
	return NULL;
}

static void *sleeper(void *a)
{
	(void)a;
	long r = fx(&page[8], FUTEX_WAIT_PRIVATE, 0, NULL, NULL, 0);
	if (r != 0) note("FUTEX_WAIT on a dropped page", r, errno);
	return NULL;
}

/* kernel log lines naming a page fault under a spinlock, -1 when unreadable */
static int kmsg_spin_faults(void)
{
	int fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
	if (fd < 0) return -1;
	char b[1024];
	int n = 0;
	for (;;) {
		ssize_t r = read(fd, b, sizeof b - 1);
		if (r < 0) { if (errno == EPIPE) continue; break; }
		b[r] = 0;
		if (strstr(b, "under a spinlock")) n++;
	}
	close(fd);
	return n;
}

int main(void)
{
	page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (page == MAP_FAILED) { puts("FAIL mmap"); return 1; }
	int before = kmsg_spin_faults();
	pthread_t d, c[4];
	pthread_create(&d, NULL, dropper, NULL);
	for (int i = 0; i < 4; i++) pthread_create(&c[i], NULL, caller, (void *)(intptr_t)i);
	sleep(3);
	stop = 1;
	pthread_join(d, NULL);
	for (int i = 0; i < 4; i++) pthread_join(c[i], NULL);

	madvise(page, 4096, MADV_DONTNEED);
	pthread_t s;
	pthread_create(&s, NULL, sleeper, NULL);
	usleep(200000);
	madvise(page, 4096, MADV_DONTNEED);
	for (int i = 0; i < 50; i++) {   /* until it is woken: it may not have slept yet */
		page[8] = 0;
		if (fx(&page[8], FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0) == 1) break;
		usleep(100000);
	}
	pthread_join(s, NULL);

	int after = kmsg_spin_faults();
	if (bad) { printf("FAIL %ld of %ld calls wrong: %s\n", bad, calls, why); return 1; }
	if (before >= 0 && after > before) { printf("FAIL the kernel faulted a futex word in under a spinlock (%d log lines)\n", after - before); return 1; }
	printf("calls %ld\nOK\n", calls);
	return 0;
}
