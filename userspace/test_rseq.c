/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* rseq(2), as Linux does it: a thread registers a 32-byte aligned struct rseq
 * (length 32 or more, a signature) and the kernel keeps cpu_id in it current, so
 * it matches getcpu(2) and follows the thread to another CPU. Registering again
 * is EBUSY (same area and signature), EPERM (other signature) or EINVAL (other
 * area); a short or misaligned area or unknown flags are EINVAL. Unregistering
 * needs the same area, length (EINVAL) and signature (EPERM), and leaves
 * cpu_id at -1. A critical section described by rseq_cs is restarted at
 * abort_ip when a signal handler runs or the thread is preempted inside it.
 * glibc (2.35 and later) registers its own area at thread start: the test
 * checks it, then unregisters it to test with its own. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <unistd.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <sys/syscall.h>

#ifndef SYS_rseq
#if defined(__x86_64__)
#define SYS_rseq 334
#elif defined(__aarch64__) || defined(__riscv)
#define SYS_rseq 293
#endif
#endif

#define FLAG_UNREGISTER 1
#if defined(__x86_64__)
#define SIG 0x53053053u   /* the signature glibc and librseq use on x86 */
#else
#define SIG 0xd428bc00u
#endif

struct rseq_area {
	uint32_t cpu_id_start;
	uint32_t cpu_id;
	uint64_t rseq_cs;
	uint32_t flags;
	uint32_t node_id;
	uint32_t mm_cid;
	char     pad[4];
} __attribute__((aligned(32)));

/* glibc's own area, when it registered one (absent with musl) */
extern const ptrdiff_t __rseq_offset __attribute__((weak));
extern const unsigned int __rseq_size __attribute__((weak));
extern const unsigned int __rseq_flags __attribute__((weak));

static struct rseq_area area, other;
static char raw[96] __attribute__((aligned(32)));
static int fails;

static long rseq(void *a, uint32_t len, int flags, uint32_t sig)
{
	return syscall(SYS_rseq, a, len, flags, sig);
}

static void fail(const char *what, long r)
{
	printf("FAIL %s: r=%ld errno=%d\n", what, r, errno);
	fails++;
}

static void expect_err(const char *what, long r, int e)
{
	if (r != -1 || errno != e) fail(what, r);
}

static int getcpu_sys(void)
{
	unsigned c = ~0u;
	if (syscall(SYS_getcpu, &c, NULL, NULL)) return -1;
	return (int)c;
}

static int pin(int cpu)
{
	cpu_set_t s;
	CPU_ZERO(&s);
	CPU_SET(cpu, &s);
	return sched_setaffinity(0, sizeof(s), &s);
}

#if defined(__x86_64__)
/* A critical section that spins until *stop is set (a signal handler sets it)
 * or n rounds pass. 1: it ran to its end; 2: the kernel moved it to abort_ip. */
static int cs_spin(struct rseq_area *a, volatile int *stop, unsigned long n)
{
	int r;
	__asm__ volatile(
		".pushsection .data.rseq_cs_%=, \"aw\"\n"
		".balign 32\n"
		"3%=: .long 0, 0\n"
		".quad 1%=f, 2%=f - 1%=f, 4%=f\n"
		".popsection\n"
		"leaq 3%=b(%%rip), %%rax\n"
		"movq %%rax, 8(%[a])\n"
		"1%=:\n"
		"cmpl $0, (%[stop])\n"
		"jne 2%=f\n"
		"decq %[n]\n"
		"jnz 1%=b\n"
		"2%=:\n"
		"movl $1, %[r]\n"
		"jmp 5%=f\n"
		".long 0x53053053\n"
		"4%=:\n"
		"movl $2, %[r]\n"
		"5%=:\n"
		"movq $0, 8(%[a])\n"
		: [r] "=&r"(r), [n] "+r"(n)
		: [a] "r"(a), [stop] "r"(stop)
		: "rax", "memory", "cc");
	return r;
}

static volatile int stop;
static void on_alarm(int s) { (void)s; stop = 1; }

static void test_abort(void)
{
	/* a signal handler run inside the section: the thread resumes at abort_ip */
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_alarm;
	sigaction(SIGALRM, &sa, NULL);
	struct itimerval it = { { 0, 0 }, { 0, 50000 } };
	stop = 0;
	setitimer(ITIMER_REAL, &it, NULL);
	int r = cs_spin(&area, &stop, ~0ul >> 1);
	if (r != 2) fail("signal in critical section did not abort", r);

	/* preempted inside it by another task on the same CPU: restarted too */
	int cpu = getcpu_sys();
	pid_t c = fork();
	if (c == 0) {
		pin(cpu);
		for (;;) __asm__ volatile("" ::: "memory");
	}
	static volatile int never;
	r = 0;
	for (int i = 0; i < 20 && r != 2; i++) r = cs_spin(&area, &never, 1ul << 28);
	kill(c, SIGKILL);
	waitpid(c, NULL, 0);
	if (r != 2) fail("preemption in critical section did not abort", r);
}
#endif

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	int cpu0 = getcpu_sys();
	if (cpu0 < 0) { fail("getcpu", cpu0); return 1; }
	pin(cpu0);

	/* glibc's area, if it registered one: filled in like ours, then given up */
	if (&__rseq_size && &__rseq_offset && __rseq_size) {
		struct rseq_area *g = (struct rseq_area *)((char *)__builtin_thread_pointer() + __rseq_offset);
		if ((int)g->cpu_id != getcpu_sys() || (int)g->cpu_id != sched_getcpu())
			fail("glibc's area cpu_id", (long)(int)g->cpu_id);
		/* glibc registers 32 bytes, or more when the kernel's feature size is larger */
		uint32_t len = 32;
		while (len <= 256 && rseq(g, len, FLAG_UNREGISTER, ~SIG) == -1 && errno == EINVAL) len += 32;
		if (errno != EPERM) fail("unregister glibc's with a wrong signature", -1);
		long r = rseq(g, len, FLAG_UNREGISTER, SIG);
		if (r) fail("unregister glibc's area", r);
		if (g->cpu_id != (uint32_t)-1 || sched_getcpu() != getcpu_sys())
			fail("glibc's sched_getcpu after unregister", (long)(int)g->cpu_id);
	}

	/* bad registrations */
	expect_err("length 16", rseq(&area, 16, 0, SIG), EINVAL);
	expect_err("misaligned", rseq(raw + 4, 32, 0, SIG), EINVAL);
	expect_err("unknown flags", rseq(&area, 32, 2, SIG), EINVAL);
	expect_err("unregister unregistered", rseq(&area, 32, FLAG_UNREGISTER, SIG), EINVAL);

	area.cpu_id = (uint32_t)-1;
	long r = rseq(&area, 32, 0, SIG);
	if (r) { fail("register", r); printf("FAIL rseq\n"); return 1; }
	if ((int)area.cpu_id != getcpu_sys() || area.cpu_id_start != area.cpu_id)
		fail("cpu_id after register", (long)(int)area.cpu_id);
	int sc = sched_getcpu();
	if ((int)area.cpu_id != sc) {
		printf("FAIL cpu_id %d, sched_getcpu %d, getcpu %d\n", (int)area.cpu_id, sc, getcpu_sys());
		fails++;
	}
	if (area.node_id != 0) fail("node_id", area.node_id);

	expect_err("register twice", rseq(&area, 32, 0, SIG), EBUSY);
	expect_err("register twice, other signature", rseq(&area, 32, 0, ~SIG), EPERM);
	expect_err("register a second area", rseq(&other, 32, 0, SIG), EINVAL);
	expect_err("register, other length", rseq(&area, 64, 0, SIG), EINVAL);

	/* moved to every other CPU, cpu_id follows */
	long n = sysconf(_SC_NPROCESSORS_ONLN);
	for (int c = 0; c < n && c < 8; c++) {
		if (pin(c)) continue;
		sched_yield();
		int now = getcpu_sys();
		if ((int)area.cpu_id != now || (int)area.cpu_id_start != now) {
			printf("FAIL cpu_id after moving to cpu %d: %d, getcpu %d\n", c, (int)area.cpu_id, now);
			fails++;
		}
	}
	pin(cpu0);
	sched_yield();

#if defined(__x86_64__)
	test_abort();
#endif

	expect_err("unregister, other signature", rseq(&area, 32, FLAG_UNREGISTER, ~SIG), EPERM);
	expect_err("unregister, other length", rseq(&area, 64, FLAG_UNREGISTER, SIG), EINVAL);
	expect_err("unregister, other area", rseq(&other, 32, FLAG_UNREGISTER, SIG), EINVAL);
	r = rseq(&area, 32, FLAG_UNREGISTER, SIG);
	if (r) fail("unregister", r);
	if (area.cpu_id != (uint32_t)-1) fail("cpu_id after unregister", (long)(int)area.cpu_id);
	/* and it can be registered again */
	if ((r = rseq(&area, 32, 0, SIG)) != 0) fail("register again", r);
	rseq(&area, 32, FLAG_UNREGISTER, SIG);

	printf(fails ? "FAIL rseq\n" : "OK\n");
	return 0;
}
