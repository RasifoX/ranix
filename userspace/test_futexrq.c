// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* FUTEX_CMP_REQUEUE, as Linux: with 5 waiters, wake 2 and requeue 2 answers 4
 * (woken plus requeued), the 2 requeued wake on the second word and 1 stays
 * on the first; negative counts are EINVAL, a changed value EAGAIN, an
 * unreadable second word of a shared futex EFAULT. Ranix answered only the woken, took negative
 * counts and never read uaddr2 (LTP futex_cmp_requeue01-03). OK. */
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

static int f1, f2;
static volatile int started;

static long fx(int *a, int op, int v, long v2, int *b, int v3) { return syscall(SYS_futex, a, op, v, v2, b, v3); }

static void *waiter(void *u)
{
	(void)u;
	__atomic_add_fetch(&started, 1, __ATOMIC_SEQ_CST);
	fx(&f1, FUTEX_WAIT_PRIVATE, 0, 0, NULL, 0);
	return NULL;
}

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

int main(void)
{
	pthread_t t[5];
	for (int i = 0; i < 5; i++) pthread_create(&t[i], NULL, waiter, NULL);
	while (started < 5) usleep(1000);
	usleep(100000);   /* all asleep in FUTEX_WAIT */
	long r = fx(&f1, FUTEX_CMP_REQUEUE_PRIVATE, 2, 2, &f2, 0);
	if (r != 4) FAIL("wake 2 requeue 2 of 5: answered %ld, want 4", r);
	usleep(50000);
	long on2 = fx(&f2, FUTEX_WAKE_PRIVATE, 10, 0, NULL, 0);
	long on1 = fx(&f1, FUTEX_WAKE_PRIVATE, 10, 0, NULL, 0);
	if (on2 != 2 || on1 != 1) FAIL("after the requeue: %ld on the second word, %ld on the first, want 2 and 1", on2, on1);
	for (int i = 0; i < 5; i++) pthread_join(t[i], NULL);
	if (fx(&f1, FUTEX_CMP_REQUEUE_PRIVATE, -1, 1, &f2, 0) != -1 || errno != EINVAL) FAIL("negative wake count: errno %d", errno);
	if (fx(&f1, FUTEX_CMP_REQUEUE_PRIVATE, 1, -1, &f2, 0) != -1 || errno != EINVAL) FAIL("negative requeue count: errno %d", errno);
	if (fx(&f1, FUTEX_CMP_REQUEUE_PRIVATE, 1, 1, &f2, 1) != -1 || errno != EAGAIN) FAIL("changed value: errno %d", errno);
	int *none = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	/* a shared futex's second word must be readable */
	if (fx(&f1, FUTEX_CMP_REQUEUE, 1, 1, none, 0) != -1 || errno != EFAULT) FAIL("PROT_NONE uaddr2: errno %d", errno);
	puts("OK");
	return 0;
}
