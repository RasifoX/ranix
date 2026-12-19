// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* The futex2 calls of Linux 6.7, futex_wake (454), futex_wait (455) and
 * futex_requeue (456), and the bitsets under them. Linux: a waiter's bitset
 * (FUTEX_WAIT_BITSET's val3, futex_wait's mask) says which wakes reach it; a
 * wake whose mask shares no bit with it passes it by, and a zero bitset is
 * EINVAL. futex2 flags take FUTEX2_SIZE_U32 and FUTEX2_PRIVATE only (another
 * size, FUTEX2_NUMA: EINVAL); futex_wait's timeout is absolute on
 * CLOCK_MONOTONIC or CLOCK_REALTIME; futex_requeue moves waiters as
 * FUTEX_CMP_REQUEUE and answers woken plus requeued; the futex2 and futex(2)
 * calls wake each other's sleepers. Ranix answered ENOSYS for 454-456 and
 * FUTEX_WAKE_BITSET, and woke a bitset waiter with any wake. Linux before 6.7
 * passes the bitset part and stops at futex_wake. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define NR_WAKE 454
#define NR_WAIT 455
#define NR_REQUEUE 456
#define U32 0x02
#define PRIV 0x80
#define NUMA 0x04
struct fw { uint64_t val, uaddr; uint32_t flags, reserved; };

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static uint32_t a, b;
static volatile long got;
static int mode;   /* 0: futex_wait mask 1 on a; 1: FUTEX_WAIT_BITSET 4 on a */

static void *waiter(void *u)
{
	(void)u;
	long r = mode == 0 ? syscall(NR_WAIT, &a, 0UL, 1UL, U32 | PRIV, NULL, 0)
	                   : syscall(SYS_futex, &a, FUTEX_WAIT_BITSET_PRIVATE, 0, NULL, NULL, 4);
	got = r < 0 ? -errno : r;
	return NULL;
}

/* wake the waiter with wake(); first check that wrong() wakes nobody */
static int run(long (*wrong)(void), long (*right)(void), const char *what)
{
	pthread_t t;
	got = -1000;
	pthread_create(&t, NULL, waiter, NULL);
	usleep(100000);
	for (int i = 0; i < 10; i++) {
		long w = wrong();
		if (w != 0) { printf("FAIL %s: wrong mask woke %ld (%s)\n", what, w, strerror(errno)); return 1; }
		usleep(5000);
	}
	long w = 0;
	for (int i = 0; i < 400 && w == 0; i++) { w = right(); if (!w) usleep(5000); }
	pthread_join(t, NULL);
	if (w != 1 || got != 0) { printf("FAIL %s: woke %ld, waiter %ld\n", what, w, got); return 1; }
	return 0;
}

static long wake_bs8(void)  { return syscall(SYS_futex, &a, FUTEX_WAKE_BITSET_PRIVATE, 1, NULL, NULL, 8); }
static long wake_bs4(void)  { return syscall(SYS_futex, &a, FUTEX_WAKE_BITSET_PRIVATE, 1, NULL, NULL, 4); }
static long wake2_m2(void)  { return syscall(NR_WAKE, &a, 2UL, 1, U32 | PRIV); }
static long wake2_m1(void)  { return syscall(NR_WAKE, &a, 1UL, 1, U32 | PRIV); }
static long wake1(void)     { return syscall(SYS_futex, &a, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0); }

static int requeue(void)
{
	struct fw w[2] = { { 1, (uintptr_t)&a, U32 | PRIV, 0 }, { 0, (uintptr_t)&b, U32 | PRIV, 0 } };
	long r = syscall(NR_REQUEUE, w, 0, 0, 1);
	if (r != -1 || errno != EAGAIN) FAIL("requeue with a changed word: %ld %s", r, strerror(errno));
	if (syscall(NR_REQUEUE, w, 1, 0, 1) != -1 || errno != EINVAL) FAIL("requeue flags not EINVAL");
	w[1].flags = U32;
	if (syscall(NR_REQUEUE, w, 0, 0, 1) != -1 || errno != EINVAL) FAIL("requeue mixed flags not EINVAL");
	w[1].flags = U32 | PRIV;
	w[0].val = 0;
	pthread_t t;
	got = -1000; mode = 0;
	pthread_create(&t, NULL, waiter, NULL);
	r = 0;
	for (int i = 0; i < 400 && r == 0; i++) { r = syscall(NR_REQUEUE, w, 0, 0, 1); if (!r) usleep(5000); }
	if (r != 1) FAIL("requeue moved %ld (%s)", r, strerror(errno));
	if (syscall(NR_WAKE, &a, 0xffffffffUL, 1, U32 | PRIV) != 0) FAIL("a waiter left on the first word");
	r = syscall(NR_WAKE, &b, 0xffffffffUL, 1, U32 | PRIV);
	pthread_join(t, NULL);
	if (r != 1 || got != 0) FAIL("wake after requeue: %ld, waiter %ld", r, got);
	return 0;
}

int main(void)
{
	/* the bitset part, which Linux has had since 2.6.25; a deadline already
	 * past, so a kernel that waits anyway returns */
	struct timespec past = { 0, 1 };
	if (syscall(SYS_futex, &a, FUTEX_WAIT_BITSET_PRIVATE, 0, &past, NULL, 0) != -1 || errno != EINVAL)
		FAIL("FUTEX_WAIT_BITSET with no bit: %s", strerror(errno));
	if (syscall(SYS_futex, &a, FUTEX_WAKE_BITSET_PRIVATE, 1, NULL, NULL, 0) != -1 || errno != EINVAL)
		FAIL("FUTEX_WAKE_BITSET with no bit: %s", strerror(errno));
	mode = 1;
	if (run(wake_bs8, wake_bs4, "FUTEX_WAKE_BITSET")) return 1;

	long r = syscall(NR_WAKE, &a, 0xffffffffUL, 1, U32 | PRIV);
	if (r != 0) FAIL("futex_wake with nobody waiting: %ld %s", r, strerror(errno));
	if (syscall(NR_WAIT, &a, 1UL, 0xffffffffUL, U32 | PRIV, NULL, 0) != -1 || errno != EAGAIN)
		FAIL("futex_wait on a changed word: %s", strerror(errno));
	struct { int flags; uint64_t val, mask; } bad[] = {
		{ 0, 0, 0xffffffffUL }, { U32 | NUMA, 0, 0xffffffffUL }, { U32 | 0x100, 0, 0xffffffffUL },
		{ U32, 1UL << 32, 0xffffffffUL }, { U32, 0, 0 }, { U32, 0, 1UL << 32 }, { U32, 0, ~0UL } };
	for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++)
		if (syscall(NR_WAIT, &a, bad[i].val, bad[i].mask, bad[i].flags, NULL, 0) != -1 || errno != EINVAL)
			FAIL("futex_wait bad case %u: %s", i, strerror(errno));
	if (syscall(NR_WAKE, &a, 0UL, 1, U32) != -1 || errno != EINVAL) FAIL("futex_wake mask 0");
	if (syscall(NR_WAKE, (char *)&a + 1, 1UL, 1, U32) != -1 || errno != EINVAL) FAIL("futex_wake unaligned");

	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	ts.tv_nsec += 50000000; if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
	if (syscall(NR_WAIT, &a, 0UL, 0xffffffffUL, U32 | PRIV, &ts, CLOCK_MONOTONIC) != -1 || errno != ETIMEDOUT)
		FAIL("futex_wait monotonic deadline: %s", strerror(errno));
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_nsec += 50000000; if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
	if (syscall(NR_WAIT, &a, 0UL, 0xffffffffUL, U32 | PRIV, &ts, CLOCK_REALTIME) != -1 || errno != ETIMEDOUT)
		FAIL("futex_wait realtime deadline: %s", strerror(errno));
	if (syscall(NR_WAIT, &a, 0UL, 0xffffffffUL, U32 | PRIV, &ts, CLOCK_BOOTTIME) != -1 || errno != EINVAL)
		FAIL("futex_wait on CLOCK_BOOTTIME: %s", strerror(errno));

	mode = 0;
	if (run(wake2_m2, wake2_m1, "futex_wake")) return 1;
	if (run(wake2_m2, wake1, "FUTEX_WAKE on a futex_wait sleeper")) return 1;
	if (requeue()) return 1;
	printf("OK\n");
	return 0;
}
