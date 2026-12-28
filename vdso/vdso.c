/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Ranix vDSO — user-space fast paths for clock_gettime/gettimeofday that read
 * the kernel's shared vvar page instead of trapping. Built as a freestanding
 * PIC shared object; the kernel maps it (plus the vvar one page below it) into
 * every process and points AT_SYSINFO_EHDR at it. libc parses the ELF and calls
 * the symbols by name+version: x86_64 wants __vdso_* under LINUX_2.6, aarch64
 * wants __kernel_* under LINUX_2.6.39. Unsupported clocks fall back to the real
 * syscall from inside the vDSO (as glibc's does), so the caller always gets an
 * answer. */
#include <stdint.h>
#include <uapi/vdso.h>

struct vts { long tv_sec; long tv_nsec; };
struct vtv { long tv_sec; long tv_usec; };

#if defined(__x86_64__)
#define VNAME(f)  __vdso_##f
#define SYS_clock_gettime_   228
#define SYS_gettimeofday_    96
#define SYS_clock_getres_    229
#else
#define VNAME(f)  __kernel_##f
#define SYS_clock_gettime_   113
#define SYS_gettimeofday_    169
#define SYS_clock_getres_    114
#endif

/* The page below the image (vdso_layout.lds): hidden, so its address is taken
 * relative to the code and needs no relocation. */
extern const volatile struct vdso_vvar vvar_page __attribute__((visibility("hidden")));
#define VVAR (&vvar_page)

static inline uint64_t read_cnt(void)
{
#if defined(__aarch64__)
	uint64_t c;
	__asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(c));
	return c;
#elif defined(__x86_64__)
	uint32_t lo, hi;
	__asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
	return ((uint64_t)hi << 32) | lo;
#else
	return 0;
#endif
}

/* Between a look at vvar's sequence number and the values it guards: the reads
 * stay in this order. x86_64 keeps loads in order by itself. */
static inline void read_order(void)
{
#if defined(__aarch64__)
	__asm__ volatile("dmb ishld" ::: "memory");
#else
	__asm__ volatile("" ::: "memory");
#endif
}

static inline long vsyscall2(long n, long a, long b)
{
#if defined(__aarch64__)
	register long x8 __asm__("x8") = n;
	register long x0 __asm__("x0") = a;
	register long x1 __asm__("x1") = b;
	__asm__ volatile("svc 0" : "+r"(x0) : "r"(x8), "r"(x1) : "memory", "cc");
	return x0;
#elif defined(__x86_64__)
	long ret;
	register long r10 __asm__("r10");
	(void)r10;
	__asm__ volatile("syscall" : "=a"(ret) : "a"(n), "D"(a), "S"(b)
	                 : "rcx", "r11", "memory");
	return ret;
#else
	(void)n; (void)a; (void)b; return -38;
#endif
}

int VNAME(clock_gettime)(int clk, struct vts *ts)
{
	const volatile struct vdso_vvar *v = VVAR;
	/* Only CLOCK_REALTIME is served from vvar. CLOCK_MONOTONIC/BOOTTIME carry a
	 * per-process time-namespace offset the global vvar can't express, so they
	 * fall back to the syscall (which applies it). REALTIME is timens-invariant. */
	int mono = clk == 1 || clk == 4 || clk == 7;     /* MONOTONIC, MONOTONIC_RAW (the same clock here), BOOTTIME */
	if (clk != 0 /*REALTIME*/ && !(mono && !v->timens_used))
		return (int)vsyscall2(SYS_clock_gettime_, clk, (long)ts);
	/* Without a calibrated counter vvar is only the last tick's snapshot, up to
	 * 10 ms behind the kernel clock: a deadline built from it fires that early. */
	if (!v->cnt_valid)
		return (int)vsyscall2(SYS_clock_gettime_, clk, (long)ts);
	for (;;) {
		uint32_t s = v->seq;
		if (s & 1u) continue;
		read_order();
		int64_t sec  = mono ? v->mono_sec : v->real_sec;
		int64_t nsec = mono ? v->mono_nsec : v->real_nsec;
		if (clk == 7) { sec += v->boot_off_sec; nsec += v->boot_off_nsec; }   /* BOOTTIME: + time asleep */
		/* the counter can go away between the check above and this period (the
		 * sleep's refresh): the snapshot alone is the refresh's time, behind what
		 * this reader already returned (46-67 ns back per sleep) */
		if (!v->cnt_valid)
			return (int)vsyscall2(SYS_clock_gettime_, clk, (long)ts);
		uint64_t delta = read_cnt() - v->cnt_base;
		/* The CPU may read the counter before the loads above it, so before a base
		 * that is new: that count is the base, not one from the far future. */
		if ((int64_t)delta < 0) delta = 0;
		nsec += (int64_t)((delta * v->cnt_mult) >> v->cnt_shift);
		read_order();
		if (v->seq != s) continue;
		sec  += nsec / 1000000000;
		nsec %= 1000000000;
		ts->tv_sec = sec;
		ts->tv_nsec = nsec;
		return 0;
	}
}

int VNAME(gettimeofday)(struct vtv *tv, void *tz)
{
	if (tz) return (int)vsyscall2(SYS_gettimeofday_, (long)tv, (long)tz);
	struct vts ts;
	if (VNAME(clock_gettime)(0, &ts) != 0)
		return (int)vsyscall2(SYS_gettimeofday_, (long)tv, (long)tz);
	if (tv) { tv->tv_sec = ts.tv_sec; tv->tv_usec = ts.tv_nsec / 1000; }
	return 0;
}

int VNAME(clock_getres)(int clk, struct vts *ts)
{
	return (int)vsyscall2(SYS_clock_getres_, clk, (long)ts);
}

/* Where a signal handler without a restorer returns to (glibc sets none here).
 * libgcc's unwinder and gdb know a signal frame by these two instructions; the
 * nop is for an unwinder that looks up the function at the return address - 1. */
#if defined(__aarch64__)
__asm__(
"	.text\n"
"	.balign	16\n"
"	nop\n"
"	.global	__kernel_rt_sigreturn\n"
"	.type	__kernel_rt_sigreturn, %function\n"
"__kernel_rt_sigreturn:\n"
"	mov	x8, #139\n"
"	svc	#0\n"
"	.size	__kernel_rt_sigreturn, . - __kernel_rt_sigreturn\n");
#endif

#if defined(__x86_64__)
long __vdso_time(long *tp)
{
	struct vts ts;
	if (__vdso_clock_gettime(0, &ts) != 0) {
		register long r10 __asm__("r10"); (void)r10;
		long ret;
		__asm__ volatile("syscall" : "=a"(ret) : "a"(201L), "D"((long)tp) : "rcx","r11","memory");
		return ret;
	}
	if (tp) *tp = ts.tv_sec;
	return ts.tv_sec;
}

/* The CPU number is not in a place user mode can read (Linux puts it in
 * TSC_AUX for rdpid), so ask the kernel: a constant 0 here made musl's
 * sched_getcpu, and glibc's without rseq, say 0 on every CPU. */
int __vdso_getcpu(unsigned *cpu, unsigned *node, void *unused)
{
	long ret;
	__asm__ volatile("syscall" : "=a"(ret) : "a"(309L), "D"(cpu), "S"(node), "d"(unused)
	                 : "rcx", "r11", "memory");
	return (int)ret;
}
#endif
