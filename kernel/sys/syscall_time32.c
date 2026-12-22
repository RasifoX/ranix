/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── time32: the calls a 32-bit ABI keeps with 32-bit time fields ────────────
 * A 32-bit ABI (o32, arm, i386) has two of each time call: the original, whose
 * timespec/timeval/rusage fields are the ABI's 32-bit longs, and a *_time64
 * successor with 64-bit fields. musl uses the original whenever the value fits
 * 32 bits, so both must work. The kernel's handlers speak the 64-bit structs;
 * each call here reads the 32-bit struct, stages its 64-bit form on the
 * caller's own stack below sp (a 32-bit ABI has no red zone there, and the
 * handler then reads it as any user argument), calls the handler and writes
 * any result back in 32-bit form.
 *
 * Compiled into syscall.c for every arch; an ABI that has these calls lists
 * them in its asm/syscall_legacy.h. 64-bit ABIs call none of them.
 *
 * Linux keeps the same pair (kernel/time/time.c's old_timespec32 helpers). */

typedef struct { int32_t sec, frac; } t32_t;     /* old_timespec32 / old_timeval32 */
typedef struct { int64_t sec, frac; } t64_t;     /* linux_timespec_t / linux_timeval_t */

#define T32_UNUSED __attribute__((unused))

/* a stage area on the user stack: slot i of 64 bytes, 1 KB under sp */
static uintptr_t t32_stage(int slot)
{
	process_t *p = task_current();
	arch_context_t *c = p->uctx ? p->uctx : p->ctx;
	return (((uintptr_t)CTX_SP(c) - 1024) & ~(uintptr_t)63) - (uintptr_t)slot * 64;
}

/* n 32-bit pairs at u into 64-bit pairs at the stage s */
static int t32_in(uintptr_t s, const void *u, int n)
{
	t32_t a[4];
	t64_t b[4];
	if (n > 4 || copy_from_user(a, u, (size_t)n * sizeof(t32_t)) != 0) return -1;
	for (int i = 0; i < n; i++) { b[i].sec = a[i].sec; b[i].frac = a[i].frac; }
	return copy_to_user((void *)s, b, (size_t)n * sizeof(t64_t)) != 0 ? -1 : 0;
}

/* n 64-bit pairs at the stage s back out as 32-bit pairs at u */
static int t32_out(void *u, uintptr_t s, int n)
{
	t64_t b[4];
	t32_t a[4];
	if (n > 4 || copy_from_user(b, (const void *)s, (size_t)n * sizeof(t64_t)) != 0) return -1;
	for (int i = 0; i < n; i++) { a[i].sec = (int32_t)b[i].sec; a[i].frac = (int32_t)b[i].frac; }
	return copy_to_user(u, a, (size_t)n * sizeof(t32_t)) != 0 ? -1 : 0;
}

#define T32_IN(st, u, n)  do { if ((u) && t32_in((st), (u), (n)) != 0) return -EFAULT; } while (0)
#define T32_PTR(st, u)    ((u) ? (void *)(st) : NULL)

static T32_UNUSED long sys_nanosleep_time32(const void *req, void *rem)
{
	uintptr_t a = t32_stage(0), b = t32_stage(1);
	if (!req) return -EFAULT;
	T32_IN(a, req, 1);
	long r = sys_nanosleep((linux_timespec_t *)a, T32_PTR(b, rem));
	if (rem && r == -EINTR) t32_out(rem, b, 1);
	return r;
}

static T32_UNUSED long sys_clock_nanosleep_time32(int clk, int flags, const void *req, void *rem)
{
	uintptr_t a = t32_stage(0), b = t32_stage(1);
	if (!req) return -EFAULT;
	T32_IN(a, req, 1);
	long r = sys_clock_nanosleep(clk, flags, (linux_timespec_t *)a, T32_PTR(b, rem));
	if (rem && r == -EINTR) t32_out(rem, b, 1);
	return r;
}

static T32_UNUSED long sys_clock_gettime_time32(int clk, void *tp)
{
	uintptr_t a = t32_stage(0);
	long r = sys_clock_gettime(clk, T32_PTR(a, tp));
	if (r == 0 && tp && t32_out(tp, a, 1) != 0) return -EFAULT;
	return r;
}

static T32_UNUSED long sys_clock_getres_time32(int clk, void *tp)
{
	uintptr_t a = t32_stage(0);
	long r = sys_clock_getres(clk, T32_PTR(a, tp));
	if (r == 0 && tp && t32_out(tp, a, 1) != 0) return -EFAULT;
	return r;
}

static T32_UNUSED long sys_clock_settime_time32(int clk, const void *tp)
{
	uintptr_t a = t32_stage(0);
	if (!tp) return -EFAULT;
	T32_IN(a, tp, 1);
	return sys_clock_settime(clk, (const linux_timespec_t *)a);
}

static T32_UNUSED long sys_gettimeofday_time32(void *tv, void *tz)
{
	uintptr_t a = t32_stage(0);
	long r = sys_gettimeofday(T32_PTR(a, tv), tz);
	if (r == 0 && tv && t32_out(tv, a, 1) != 0) return -EFAULT;
	return r;
}

static T32_UNUSED long sys_settimeofday_time32(const void *tv, const void *tz)
{
	uintptr_t a = t32_stage(0);
	T32_IN(a, tv, 1);
	return sys_settimeofday(T32_PTR(a, tv), tz);
}

/* the 4th argument is a timeout only for the waiting operations; for the
 * requeue ones it is a count, passed as is */
static T32_UNUSED long sys_futex_time32(uint32_t *uaddr, int op, uint32_t val, const void *ts,
                                       uint32_t *uaddr2, uint32_t val3)
{
	int cmd = op & 127;
	if (ts && (cmd == 0 || cmd == 6 || cmd == 9 || cmd == 11 || cmd == 13)) {   /* WAIT, LOCK_PI, WAIT_BITSET, WAIT_REQUEUE_PI, LOCK_PI2 */
		uintptr_t a = t32_stage(0);
		T32_IN(a, ts, 1);
		ts = (const void *)a;
	}
	return sys_futex(uaddr, op, val, (void *)ts, uaddr2, val3);
}

static T32_UNUSED long sys_ppoll_time32(linux_pollfd_t *fds, uint64_t n, const void *ts, void *mask, size_t ssz)
{
	uintptr_t a = t32_stage(0);
	T32_IN(a, ts, 1);
	return sys_ppoll(fds, n, T32_PTR(a, ts), mask, ssz);
}

static T32_UNUSED long sys_pselect6_time32(int n, uint64_t *r, uint64_t *w, uint64_t *e, const void *ts, void *sig)
{
	uintptr_t a = t32_stage(0);
	T32_IN(a, ts, 1);
	return sys_pselect6(n, r, w, e, T32_PTR(a, ts), sig);
}

static T32_UNUSED long sys_select_time32(int n, uint64_t *r, uint64_t *w, uint64_t *e, const void *tv)
{
	uintptr_t a = t32_stage(0);
	T32_IN(a, tv, 1);
	return sys_select(n, r, w, e, T32_PTR(a, tv));
}

static T32_UNUSED long sys_rt_sigtimedwait_time32(const uint64_t *set, void *info, const void *ts, size_t sz)
{
	uintptr_t a = t32_stage(0);
	T32_IN(a, ts, 1);
	return sys_rt_sigtimedwait(set, info, T32_PTR(a, ts), sz);
}

static T32_UNUSED long sys_utimensat_time32(int dfd, const char *path, const void *ts, int flags)
{
	uintptr_t a = t32_stage(0);
	T32_IN(a, ts, 2);
	return sys_utimensat(dfd, path, T32_PTR(a, ts), flags);
}

static T32_UNUSED long sys_timerfd_settime_time32(int fd, int flags, const void *nv, void *ov)
{
	uintptr_t a = t32_stage(0), b = t32_stage(1);
	if (!nv) return -EFAULT;
	T32_IN(a, nv, 2);
	long r = sys_timerfd_settime(fd, flags, (linux_itimerspec_t *)a, T32_PTR(b, ov));
	if (r == 0 && ov && t32_out(ov, b, 2) != 0) return -EFAULT;
	return r;
}

static T32_UNUSED long sys_timerfd_gettime_time32(int fd, void *cur)
{
	uintptr_t a = t32_stage(0);
	long r = sys_timerfd_gettime(fd, T32_PTR(a, cur));
	if (r == 0 && cur && t32_out(cur, a, 2) != 0) return -EFAULT;
	return r;
}

static T32_UNUSED long sys_timer_settime_time32(int id, int flags, const void *nv, void *ov)
{
	uintptr_t a = t32_stage(0), b = t32_stage(1);
	if (!nv) return -EINVAL;   /* as the 64-bit call */
	T32_IN(a, nv, 2);
	long r = sys_timer_settime(id, flags, (const kits_t *)a, T32_PTR(b, ov));
	if (r == 0 && ov && t32_out(ov, b, 2) != 0) return -EFAULT;
	return r;
}

static T32_UNUSED long sys_timer_gettime_time32(int id, void *cur)
{
	uintptr_t a = t32_stage(0);
	long r = sys_timer_gettime(id, T32_PTR(a, cur));
	if (r == 0 && cur && t32_out(cur, a, 2) != 0) return -EFAULT;
	return r;
}

static T32_UNUSED long sys_setitimer_time32(int which, const void *nv, void *ov)
{
	uintptr_t a = t32_stage(0), b = t32_stage(1);
	T32_IN(a, nv, 2);
	long r = sys_setitimer(which, T32_PTR(a, nv), T32_PTR(b, ov));
	if (r == 0 && ov && t32_out(ov, b, 2) != 0) return -EFAULT;
	return r;
}

static T32_UNUSED long sys_getitimer_time32(int which, void *cur)
{
	uintptr_t a = t32_stage(0);
	long r = sys_getitimer(which, T32_PTR(a, cur));
	if (r == 0 && cur && t32_out(cur, a, 2) != 0) return -EFAULT;
	return r;
}

static T32_UNUSED long sys_sched_rr_get_interval_time32(pid_t pid, void *ts)
{
	uintptr_t a = t32_stage(0);
	long r = sys_sched_rr_get_interval(pid, T32_PTR(a, ts));
	if (r == 0 && ts && t32_out(ts, a, 1) != 0) return -EFAULT;
	return r;
}

/* struct rusage: two timevals and 14 longs; 144 bytes staged, 72 written */
static int rusage_out32(void *u, uintptr_t s)
{
	int64_t w[18];
	int32_t n[18];
	if (copy_from_user(w, (const void *)s, sizeof w) != 0) return -1;
	for (int i = 0; i < 18; i++) n[i] = (int32_t)w[i];
	return copy_to_user(u, n, sizeof n) != 0 ? -1 : 0;
}

static T32_UNUSED long sys_getrusage_time32(int who, void *ru)
{
	uintptr_t a = t32_stage(4) - 256;   /* 144 bytes: clear of the other slots */
	long r = sys_getrusage(who, T32_PTR(a, ru));
	if (r == 0 && ru && rusage_out32(ru, a) != 0) return -EFAULT;
	return r;
}

static T32_UNUSED long sys_wait4_time32(pid_t pid, int *status, int options, void *ru)
{
	uintptr_t a = t32_stage(4) - 256;
	long r = sys_waitpid(pid, status, options, T32_PTR(a, ru));
	if (r > 0 && ru && rusage_out32(ru, a) != 0) return -EFAULT;
	return r;
}

/* waitid never got a *_time64 form: its rusage is the 32-bit one on every
 * 32-bit ABI. Written only when a child was there, and the handler does not say
 * whether one was: staged from what the caller's struct holds, it goes back as
 * it was if nothing was written. */
static T32_UNUSED long sys_waitid_time32(int idtype, int id, void *infop, int options, void *ru)
{
	uintptr_t a = t32_stage(4) - 256;
	if (ru) {
		int32_t n[18];
		int64_t w[18];
		if (copy_from_user(n, ru, sizeof n) != 0) return -EFAULT;
		for (int i = 0; i < 18; i++) w[i] = n[i];
		if (copy_to_user((void *)a, w, sizeof w) != 0) return -EFAULT;
	}
	long r = sys_waitid(idtype, id, infop, options, T32_PTR(a, ru));
	if (r == 0 && ru && rusage_out32(ru, a) != 0) return -EFAULT;
	return r;
}

static T32_UNUSED long sys_utimes_time32(int dfd, const char *path, const void *tv)
{
	uintptr_t a = t32_stage(0);
	T32_IN(a, tv, 2);
	return utimes_common(dfd, path, T32_PTR(a, tv));
}

static T32_UNUSED long sys_recvmmsg_time32(int fd, void *uvec, uint32_t vlen, int flags, void *ts)
{
	uintptr_t a = t32_stage(0);
	T32_IN(a, ts, 1);
	long r = sys_recvmmsg(fd, uvec, vlen, flags, T32_PTR(a, ts));
	if (r > 0 && ts && t32_out(ts, a, 1) != 0) return -EFAULT;
	return r;
}

/* the older sendfile's offset is a long too: a file past 2 GB is EOVERFLOW, and
 * a copy ends there */
static T32_UNUSED long sys_sendfile_off32(int out_fd, int in_fd, int32_t *offset, size_t count)
{
	uintptr_t a = t32_stage(0);
	int32_t o;
	int64_t at;
	if (!offset) return sys_sendfile(out_fd, in_fd, NULL, count);
	if (copy_from_user(&o, offset, sizeof o) != 0) return -EFAULT;
	if (o == 0x7fffffff) return -EOVERFLOW;
	if (o >= 0 && count > (size_t)(0x7fffffff - o)) count = (size_t)(0x7fffffff - o);
	at = o;
	if (copy_to_user((void *)a, &at, sizeof at) != 0) return -EFAULT;
	long r = sys_sendfile(out_fd, in_fd, (int64_t *)a, count);
	if (copy_from_user(&at, (const void *)a, sizeof at) != 0) return -EFAULT;
	o = (int32_t)at;
	return copy_to_user(offset, &o, sizeof o) != 0 ? -EFAULT : r;
}
