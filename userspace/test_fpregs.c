/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The vector registers and the floating-point control word stay a program's own.
 *
 * Every register is filled, one system call is made, and every register is read
 * again, all in one piece of assembly, so nothing but the kernel can have changed
 * them. The call sleeps on an idle CPU, waits for another program with other values
 * on the same CPU, moves to another CPU, gets a signal whose handler overwrites
 * them, or forks: the child starts with its parent's values, whatever the parent
 * does to its own before the child first runs. Or it stops the program for a tracer,
 * which reads them and puts others in their place. exec starts from the reset state. */
#define _GNU_SOURCE
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__aarch64__)
#define NVEC 32
#define CTL_MASK  0x07c00000u   /* FPCR: AHP, DN, FZ and the rounding mode */
#define CTL_RESET 0u
typedef struct { uint64_t v[NVEC][2]; uint64_t ctl, flags; } __attribute__((aligned(16))) regs_t;

static long call(long nr, long a0, long a1, long a2, long a3, const regs_t *in, regs_t *out)
{
	register long x8 __asm__("x8") = nr;
	register long x0 __asm__("x0") = a0;
	register long x1 __asm__("x1") = a1;
	register long x2 __asm__("x2") = a2;
	register long x3 __asm__("x3") = a3;
	register long x4 __asm__("x4") = 0;
	register uint64_t t0 __asm__("x9"), t1 __asm__("x10");
	__asm__ volatile(
	"ldp q0, q1, [%[in], #0]\n	ldp q2, q3, [%[in], #32]\n"
	"ldp q4, q5, [%[in], #64]\n	ldp q6, q7, [%[in], #96]\n"
	"ldp q8, q9, [%[in], #128]\n	ldp q10, q11, [%[in], #160]\n"
	"ldp q12, q13, [%[in], #192]\n	ldp q14, q15, [%[in], #224]\n"
	"ldp q16, q17, [%[in], #256]\n	ldp q18, q19, [%[in], #288]\n"
	"ldp q20, q21, [%[in], #320]\n	ldp q22, q23, [%[in], #352]\n"
	"ldp q24, q25, [%[in], #384]\n	ldp q26, q27, [%[in], #416]\n"
	"ldp q28, q29, [%[in], #448]\n	ldp q30, q31, [%[in], #480]\n"
	"ldp %[t0], %[t1], [%[c]]\n	msr fpcr, %[t0]\n	msr fpsr, %[t1]\n"
	"svc #0\n"
	"mrs %[t0], fpcr\n	mrs %[t1], fpsr\n	stp %[t0], %[t1], [%[d]]\n"
	"stp q0, q1, [%[out], #0]\n	stp q2, q3, [%[out], #32]\n"
	"stp q4, q5, [%[out], #64]\n	stp q6, q7, [%[out], #96]\n"
	"stp q8, q9, [%[out], #128]\n	stp q10, q11, [%[out], #160]\n"
	"stp q12, q13, [%[out], #192]\n	stp q14, q15, [%[out], #224]\n"
	"stp q16, q17, [%[out], #256]\n	stp q18, q19, [%[out], #288]\n"
	"stp q20, q21, [%[out], #320]\n	stp q22, q23, [%[out], #352]\n"
	"stp q24, q25, [%[out], #384]\n	stp q26, q27, [%[out], #416]\n"
	"stp q28, q29, [%[out], #448]\n	stp q30, q31, [%[out], #480]\n"
	"msr fpcr, xzr\n"
	: "+r"(x0), [t0] "=&r"(t0), [t1] "=&r"(t1)
	: "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), [in] "r"(in->v), [out] "r"(out->v), [c] "r"(&in->ctl), [d] "r"(&out->ctl)
	: "memory", "cc", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v8", "v9", "v10", "v11", "v12", "v13",
	  "v14", "v15", "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23", "v24", "v25", "v26", "v27", "v28",
	  "v29", "v30", "v31");
	return x0;
}
typedef struct { uint64_t v[NVEC][2]; uint32_t flags, ctl, reserved[2]; } user_t;    /* NT_PRFPREG */
static void control(regs_t *r, unsigned seed) { r->ctl = (seed & 3u) << 22 | (seed & 4u) << 22; r->flags = seed & 0x1f; }
static uint64_t control_now(void) { uint64_t c; __asm__ volatile("mrs %0, fpcr" : "=r"(c)); return c & CTL_MASK; }
static void control_set(uint64_t c) { __asm__ volatile("msr fpcr, %0" :: "r"(c)); }

#elif defined(__x86_64__)
#define NVEC 16
#define CTL_MASK  0xffc0u       /* MXCSR: masks, rounding, flush to zero */
#define CTL_RESET 0x1f80u
typedef struct { uint64_t v[NVEC][2]; uint64_t ctl, flags; } __attribute__((aligned(16))) regs_t;

static long call(long nr, long a0, long a1, long a2, long a3, const regs_t *in, regs_t *out)
{
	register long r10 __asm__("r10") = a3;
	register long r8 __asm__("r8") = 0;
	register const regs_t *ip __asm__("r12") = in;
	register regs_t *op __asm__("r13") = out;
	static const uint32_t reset = CTL_RESET;
	long rax = nr;
	__asm__ volatile(
	"movdqa 0(%[in]), %%xmm0\n	movdqa 16(%[in]), %%xmm1\n	movdqa 32(%[in]), %%xmm2\n"
	"movdqa 48(%[in]), %%xmm3\n	movdqa 64(%[in]), %%xmm4\n	movdqa 80(%[in]), %%xmm5\n"
	"movdqa 96(%[in]), %%xmm6\n	movdqa 112(%[in]), %%xmm7\n	movdqa 128(%[in]), %%xmm8\n"
	"movdqa 144(%[in]), %%xmm9\n	movdqa 160(%[in]), %%xmm10\n	movdqa 176(%[in]), %%xmm11\n"
	"movdqa 192(%[in]), %%xmm12\n	movdqa 208(%[in]), %%xmm13\n	movdqa 224(%[in]), %%xmm14\n"
	"movdqa 240(%[in]), %%xmm15\n	ldmxcsr 256(%[in])\n"
	"syscall\n"
	"movdqa %%xmm0, 0(%[out])\n	movdqa %%xmm1, 16(%[out])\n	movdqa %%xmm2, 32(%[out])\n"
	"movdqa %%xmm3, 48(%[out])\n	movdqa %%xmm4, 64(%[out])\n	movdqa %%xmm5, 80(%[out])\n"
	"movdqa %%xmm6, 96(%[out])\n	movdqa %%xmm7, 112(%[out])\n	movdqa %%xmm8, 128(%[out])\n"
	"movdqa %%xmm9, 144(%[out])\n	movdqa %%xmm10, 160(%[out])\n	movdqa %%xmm11, 176(%[out])\n"
	"movdqa %%xmm12, 192(%[out])\n	movdqa %%xmm13, 208(%[out])\n	movdqa %%xmm14, 224(%[out])\n"
	"movdqa %%xmm15, 240(%[out])\n	movq $0, 256(%[out])\n	stmxcsr 256(%[out])\n	ldmxcsr %[reset]\n"
	: "+a"(rax)
	: "D"(a0), "S"(a1), "d"(a2), "r"(r10), "r"(r8), [in] "r"(ip), [out] "r"(op), [reset] "m"(reset)
	: "memory", "cc", "rcx", "r11", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8",
	  "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
	out->flags = 0;
	return rax;
}
typedef struct { uint8_t x87[24]; uint32_t ctl, ctl_mask; uint8_t st[128]; uint64_t v[NVEC][2]; uint8_t reserved[96]; } user_t;
static void control(regs_t *r, unsigned seed) { r->ctl = CTL_RESET | (seed & 3u) << 13 | (seed & 4u) << 13 | (seed & 0x1f); r->flags = 0; }
static uint64_t control_now(void) { uint32_t c; __asm__ volatile("stmxcsr %0" : "=m"(c)); return c & CTL_MASK; }
static void control_set(uint64_t v) { uint32_t c = (uint32_t)v; __asm__ volatile("ldmxcsr %0" :: "m"(c)); }
#endif

#ifdef NVEC
#ifndef NT_PRFPREG
#define NT_PRFPREG 2
#endif
static int fails;

static void fill(regs_t *r, unsigned seed)
{
	for (int i = 0; i < NVEC; i++) {
		r->v[i][0] = 0x0101010101010101ull * (seed & 0xff) ^ (uint64_t)i << 32 ^ seed;
		r->v[i][1] = ~r->v[i][0] * 3;
	}
	control(r, seed);
}

/* 0 when out is what in was; says once per `what` where they differ */
static int differ(const char *what, int round, const regs_t *in, const regs_t *out)
{
	if (!memcmp(in, out, sizeof *in)) return 0;
	int i = 0;
	while (i < NVEC && !memcmp(in->v[i], out->v[i], 16)) i++;
	if (i < NVEC)
		printf("FAIL %s, round %d: v%d is %016llx %016llx, was %016llx %016llx\n", what, round, i,
		       (unsigned long long)out->v[i][1], (unsigned long long)out->v[i][0],
		       (unsigned long long)in->v[i][1], (unsigned long long)in->v[i][0]);
	else
		printf("FAIL %s, round %d: control %#llx flags %#llx, were %#llx %#llx\n", what, round,
		       (unsigned long long)out->ctl, (unsigned long long)out->flags,
		       (unsigned long long)in->ctl, (unsigned long long)in->flags);
	fflush(stdout);
	return 1;
}

static void pin(int cpu)
{
	cpu_set_t s;
	CPU_ZERO(&s);
	CPU_SET(cpu, &s);
	sched_setaffinity(0, sizeof s, &s);
}

/* asleep, with nobody else to run: the registers may still be there afterwards */
static void test_sleep(void)
{
	regs_t in, out;
	struct timespec ts = { 0, 300000 };
	for (int r = 0; r < 100; r++) {
		fill(&in, 7 + r);
		call(SYS_nanosleep, (long)&ts, 0, 0, 0, &in, &out);
		if (differ("sleep", r, &in, &out)) { fails++; return; }
	}
}

/* two programs in turns on one CPU, each with its own values, new ones each time */
static void turns(const char *what, unsigned seed, int from, int to, int first)
{
	regs_t in, out;
	char c = 0;
	for (int r = 0; r < 400; r++) {
		fill(&in, seed + r * 2);
		if (first && call(SYS_write, to, (long)&c, 1, 0, &in, &out) != 1) break;
		if (first && differ(what, r, &in, &out)) { fails++; break; }
		if (call(SYS_read, from, (long)&c, 1, 0, &in, &out) != 1) break;
		if (differ(what, r, &in, &out)) { fails++; break; }
		if (!first && call(SYS_write, to, (long)&c, 1, 0, &in, &out) != 1) break;
	}
}
static void test_turns(void)
{
	int a[2], b[2], st;
	if (pipe(a) || pipe(b)) { printf("FAIL pipe\n"); fails++; return; }
	pid_t p = fork();
	if (!p) {
		close(a[1]); close(b[0]);
		turns("turns, second program", 100001, a[0], b[1], 0);
		_exit(fails);
	}
	close(a[0]); close(b[1]);
	turns("turns, first program", 100000, b[0], a[1], 1);
	close(a[1]); close(b[0]);
	waitpid(p, &st, 0);
	if (st) fails++;
}

/* the child starts with the values its parent had when it called fork */
static void test_fork(void)
{
	regs_t in, other, out;
	struct timespec ts = { 0, 200000 };
	int st;
	for (int r = 0; r < 60 && !fails; r++) {
		fill(&in, 3000 + r);
		fill(&other, 9000 + r);
#ifdef __x86_64__
		long p = call(SYS_fork, 0, 0, 0, 0, &in, &out);
#else
		long p = call(SYS_clone, SIGCHLD, 0, 0, 0, &in, &out);
#endif
		if (!p) _exit(differ("fork, child", r, &in, &out));
		if (differ("fork, parent", r, &in, &out)) fails++;
		/* new values on this CPU before the child is there */
		call(SYS_nanosleep, (long)&ts, 0, 0, 0, &other, &out);
		if (differ("fork, parent after it", r, &other, &out)) fails++;
		waitpid((pid_t)p, &st, 0);
		if (st) fails++;
	}
}

static volatile int handled;
static void on_signal(int sig)
{
	regs_t in, out;
	(void)sig;
	fill(&in, 77000 + handled);
	call(SYS_getppid, 0, 0, 0, 0, &in, &out);
	if (differ("inside a handler", handled, &in, &out)) fails++;
	handled++;
}
static void test_signal(void)
{
	regs_t in, out;
	signal(SIGUSR1, on_signal);
	for (int r = 0; r < 200; r++) {
		fill(&in, 5000 + r);
		call(SYS_kill, getpid(), SIGUSR1, 0, 0, &in, &out);
		if (differ("signal", r, &in, &out)) { fails++; return; }
	}
	if (handled != 200) { printf("FAIL %d of 200 signals handled\n", handled); fails++; }
}

static void test_move(void)
{
	regs_t in, out;
	int n = (int)sysconf(_SC_NPROCESSORS_ONLN);
	for (int r = 0; r < 200 && n > 1; r++) {
		cpu_set_t s;
		CPU_ZERO(&s);
		CPU_SET(r % n, &s);
		fill(&in, 6000 + r);
		call(SYS_sched_setaffinity, 0, sizeof s, (long)&s, 0, &in, &out);
		if (differ("move to another CPU", r, &in, &out)) { fails++; return; }
	}
	pin(0);
}

/* The tracer is on the program's CPU in one round and on another in the next, so what it
 * writes has to win over registers that are still in the CPU they were last used on. */
#define TRACED 60
static void test_tracer(void)
{
	regs_t in, out, seen;
	user_t u;
	int st, n = (int)sysconf(_SC_NPROCESSORS_ONLN);
	pid_t p = fork();
	if (!p) {
		ptrace(PTRACE_TRACEME, 0, 0, 0);
		for (int r = 0; r < TRACED; r++) {
			fill(&in, 11000 + r);
			fill(&seen, 12000 + r);
			call(SYS_kill, getpid(), SIGSTOP, 0, 0, &in, &out);
			if (differ("what a tracer wrote", r, &seen, &out)) _exit(1);
		}
		_exit(0);
	}
	for (int r = 0; r < TRACED; r++) {
		struct iovec v = { &u, sizeof u };
		if (n > 1) pin(r & 1);
		if (waitpid(p, &st, 0) != p || !WIFSTOPPED(st)) break;
		memset(&seen, 0, sizeof seen);
		if (ptrace(PTRACE_GETREGSET, p, (void *)NT_PRFPREG, &v) || v.iov_len != sizeof u) {
			printf("FAIL a tracer gets %zu bytes of registers, not %zu\n", v.iov_len, sizeof u);
			fails++;
			break;
		}
		memcpy(seen.v, u.v, sizeof seen.v);
		seen.ctl = u.ctl;
#ifdef __aarch64__
		seen.flags = u.flags;
#endif
		fill(&in, 11000 + r);
		if (differ("what a tracer reads", r, &in, &seen)) { fails++; break; }
		fill(&in, 12000 + r);
		memcpy(u.v, in.v, sizeof u.v);
		u.ctl = (uint32_t)in.ctl;
#ifdef __aarch64__
		u.flags = (uint32_t)in.flags;
#endif
		if (ptrace(PTRACE_SETREGSET, p, (void *)NT_PRFPREG, &v)) { printf("FAIL a tracer cannot write them\n"); fails++; break; }
		ptrace(PTRACE_CONT, p, 0, 0);
		st = -1;
	}
	pin(0);
	if (fails) kill(p, SIGKILL);
	if (WIFSTOPPED(st) || st == -1) waitpid(p, &st, 0);
	if (st && !fails) { printf("FAIL the traced program ended with %#x\n", st); fails++; }
}

static void test_exec(const char *self)
{
	int st;
	pid_t p = fork();
	if (!p) {
		regs_t in;
		fill(&in, 3);
		control_set(in.ctl);
		execl(self, self, "control", (char *)0);
		_exit(9);
	}
	waitpid(p, &st, 0);
	if (st) { printf("FAIL exec: the control word is not at its reset value (%d)\n", st); fails++; }
}
#endif

int main(int argc, char **argv)
{
#ifdef NVEC
	if (argc > 1 && !strcmp(argv[1], "control")) return control_now() != (CTL_RESET & CTL_MASK);
	pin(0);
	test_sleep();
	test_turns();
	test_fork();
	test_signal();
	test_move();
	test_tracer();
	test_exec(argv[0]);
	if (fails) return 1;
	printf("OK\n");
#else
	(void)argc; (void)argv;
	printf("OK: no vector registers to look at here\n");
#endif
	return 0;
}
