// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* futex_waitv(2), as Linux 5.16: a thread waits on two words; a FUTEX_WAKE on
 * the second one ends the wait with index 1. A word that does not hold its
 * value is EAGAIN, an absolute timeout passes with ETIMEDOUT, bad flags or a
 * bad clock are EINVAL. Ranix had no futex_waitv (ENOSYS: LTP futex_waitv01-03;
 * Wine and Proton wait this way). OK. */
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS_futex_waitv
#define SYS_futex_waitv 449
#endif
struct fw { uint64_t val, uaddr; uint32_t flags, reserved; };
#define U32 0x02
#define PRIV 0x80

static uint32_t a, b;
static volatile long got = -100;

static long waitv(struct fw *w, unsigned n, unsigned flags, struct timespec *ts, int clk)
{
	return syscall(SYS_futex_waitv, w, n, flags, ts, clk);
}

static void *waiter(void *u)
{
	(void)u;
	struct fw w[2] = { { 0, (uintptr_t)&a, U32 | PRIV, 0 }, { 0, (uintptr_t)&b, U32 | PRIV, 0 } };
	got = waitv(w, 2, 0, NULL, 0);
	return NULL;
}

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

int main(void)
{
	pthread_t t;
	pthread_create(&t, NULL, waiter, NULL);
	long woke = 0;
	for (int i = 0; i < 200 && woke == 0; i++) {   /* until it is queued */
		usleep(5000);
		woke = syscall(SYS_futex, &b, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
	}
	pthread_join(t, NULL);
	if (woke != 1 || got != 1) FAIL("wake on the second word: woke %ld, futex_waitv answered %ld, want 1", woke, got);
	struct fw w[2] = { { 0, (uintptr_t)&a, U32 | PRIV, 0 }, { 5, (uintptr_t)&b, U32 | PRIV, 0 } };
	if (waitv(w, 2, 0, NULL, 0) != -1 || errno != EAGAIN) FAIL("a word not at its value: errno %d", errno);
	w[1].val = 0;
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	ts.tv_nsec += 50000000; if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
	if (waitv(w, 2, 0, &ts, CLOCK_MONOTONIC) != -1 || errno != ETIMEDOUT) FAIL("timeout: errno %d", errno);
	struct fw nul[2] = { { 0, (uintptr_t)&a, U32 | PRIV, 0 }, { 0, 0, U32 | PRIV, 0 } };   /* LTP futex_waitv01: it waited out the timeout */
	if (waitv(nul, 2, 0, &ts, CLOCK_MONOTONIC) != -1 || errno != EFAULT) FAIL("a NULL word: errno %d, want EFAULT", errno);
	if (waitv(w, 2, 1, NULL, 0) != -1 || errno != EINVAL) FAIL("flags 1: errno %d", errno);
	if (waitv(w, 2, 0, &ts, CLOCK_BOOTTIME) != -1 || errno != EINVAL) FAIL("CLOCK_BOOTTIME: errno %d", errno);
	w[0].flags = 0x03;   /* 64-bit size */
	if (waitv(w, 2, 0, NULL, 0) != -1 || errno != EINVAL) FAIL("size 64: errno %d", errno);
	w[0].flags = U32; w[0].reserved = 1;
	if (waitv(w, 2, 0, NULL, 0) != -1 || errno != EINVAL) FAIL("reserved set: errno %d", errno);
	if (waitv(w, 0, 0, NULL, 0) != -1 || errno != EINVAL) FAIL("no waiters: errno %d", errno);
	puts("OK");
	return 0;
}
