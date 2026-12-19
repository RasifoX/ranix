/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* futex2 (Linux 6.7): futex_wake(2), futex_wait(2) and futex_requeue(2), the
 * futex operations as calls of their own with a flags word in futex_waitv's
 * terms (FUTEX2_SIZE_U32, FUTEX2_PRIVATE). They are the same waits and wakes
 * as futex(2)'s, on the same queue (syscall_proc.c): a futex_wait sleeper is
 * woken by FUTEX_WAKE and the other way round.
 * As Linux 6.7 to 6.15, only 32-bit words are supported: any other size is
 * EINVAL, and so are FUTEX2_NUMA and FUTEX2_MPOL, which Ranix does not
 * implement (a caller that wants them falls back as on those kernels). Included
 * from kernel/syscall.c after syscall_proc.c. */

/* The futex(2) op flags for a futex2 flags word, or -EINVAL. val and mask must
 * fit the word's size. */
static int futex2_op(unsigned flags, uint64_t val, uint64_t mask)
{
	if (flags & ~(unsigned)(FUTEX2_SIZE_MASK | FUTEX2_PRIVATE_)) return -EINVAL;
	if ((flags & FUTEX2_SIZE_MASK) != FUTEX2_SIZE_U32) return -EINVAL;
	if ((val >> 32) || (mask >> 32)) return -EINVAL;
	return (flags & FUTEX2_PRIVATE_) ? FUTEX_PRIVATE_FLAG : 0;
}

/* futex_wake(uaddr, mask, nr, flags): wake up to nr waiters whose bitset meets
 * mask; the number woken. nr 0 wakes none (Linux's FLAGS_STRICT); a negative
 * nr wakes one, as Linux's loop counts it. */
static long sys_futex_wake(uint32_t *uaddr, uint64_t mask, int nr, unsigned flags)
{
	int op = futex2_op(flags, 0, mask);
	if (op < 0) return op;
	if (!mask) return -EINVAL;
	void *mm; uint32_t *key;
	int r = futex_key(task_current(), op, uaddr, &mm, &key);
	if (r) return r;
	if (!nr) return 0;
	uint64_t f = spin_lock_irq(&futex_lock);
	int woken = futex_wake_mask(mm, key, nr < 0 ? 1 : nr, NULL, NULL, 0, NULL, (uint32_t)mask);
	spin_unlock_irq(&futex_lock, f);
	return woken;
}

/* futex_wait(uaddr, val, mask, flags, timeout, clockid): sleep while the word
 * holds val, until a wake meeting mask; the timeout is an absolute time on
 * clockid, CLOCK_MONOTONIC or CLOCK_REALTIME (any other is EINVAL). */
static long sys_futex_wait2(uint32_t *uaddr, uint64_t val, uint64_t mask, unsigned flags,
                            linux_timespec_t *timeout, int clockid)
{
	int op = futex2_op(flags, val, mask);
	if (op < 0) return op;
	if (!mask) return -EINVAL;
	if (timeout && clockid != 1 /* CLOCK_MONOTONIC */ && clockid != 0 /* CLOCK_REALTIME */)
		return -EINVAL;
	if (timeout && clockid == 0) op |= FUTEX_CLOCK_REALTIME;
	process_t *self = task_current();
	void *mm; uint32_t *key;
	int r = futex_key(self, op, uaddr, &mm, &key);
	if (r) return r;
	return futex_wait(self, mm, key, uaddr, op, FUTEX_WAIT_BITSET, (uint32_t)val, timeout, (uint32_t)mask);
}

/* futex_requeue(waiters[2], flags, nr_wake, nr_requeue): FUTEX_CMP_REQUEUE
 * with each word described as futex_waitv does it; waiters[0].val is the value
 * the first word must hold. flags is reserved (EINVAL), and both words must
 * have the same flags, as Linux 6.7 mandates. */
static long sys_futex_requeue(const struct futex_waitv_u *uw, unsigned flags, int nr_wake, int nr_req)
{
	if (flags) return -EINVAL;
	struct futex_waitv_u w[2];
	if (copy_from_user(w, uw, sizeof w) != 0) return -EFAULT;
	int op = 0;
	for (int i = 0; i < 2; i++) {
		if (w[i].reserved) return -EINVAL;
		op = futex2_op(w[i].flags, w[i].val, 0);
		if (op < 0) return op;
	}
	if (w[0].flags != w[1].flags) return -EINVAL;
	process_t *self = task_current();
	uint32_t *u1 = (uint32_t *)(uintptr_t)w[0].uaddr, *u2 = (uint32_t *)(uintptr_t)w[1].uaddr;
	void *mm, *mm2; uint32_t *key, *key2;
	int r = futex_key(self, op, u1, &mm, &key);
	if (!r) r = futex_key(self, op, u2, &mm2, &key2);
	if (r) return r;
	return futex_requeue(op, u1, mm, key, u2, mm2, key2, nr_wake, nr_req, 1, (uint32_t)w[0].val);
}

static int syscall_futex2(long n, const long *a, long *ret)
{
	switch (n) {
	case SYS_ARCH_FUTEX_WAKE:  *ret = sys_futex_wake((uint32_t *)a[0], (unsigned long)a[1], (int)a[2], (unsigned)a[3]); break;
	case SYS_ARCH_FUTEX_WAIT2: *ret = sys_futex_wait2((uint32_t *)a[0], (unsigned long)a[1], (unsigned long)a[2], (unsigned)a[3], (linux_timespec_t *)a[4], (int)a[5]); break;
	case SYS_ARCH_FUTEX_REQUEUE: *ret = sys_futex_requeue((const struct futex_waitv_u *)a[0], (unsigned)a[1], (int)a[2], (int)a[3]); break;
	default:
		return 0;
	}
	return 1;
}
