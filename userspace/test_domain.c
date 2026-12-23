// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* Code the kernel runs outside itself (kernel/domain.c), broken on purpose in
 * every way its image knows (domain/selftest.c, through PR_RANIX_DOMAIN_TEST on
 * a test kernel). Each time the call must fail where it was made, the system
 * stay up, and the domain come back as a fresh instance with its granted memory
 * kept. What the calling program has must not change: its vector and segment
 * registers, its signals, its children. Prints how long a crossing takes and
 * how long the domain is away. "OK" where the architecture has no domains. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PR_RANIX_DOMAIN_TEST 0x52580021   /* include/uapi/ranix_prctl.h */
enum {                                    /* include/uapi/domain.h, DOMT_* */
	PING = 16, SPIN, SHARED, COUNT, LOG, SEGMENTS, READ_NULL, READ, WRITE, WRITE_CODE, WRITE_RO, RUN_DATA,
	UNDEFINED, PRIVILEGED, PORT_IO, VECTOR, DIVIDE, LOOP, RECURSE, BAD_CALL,
	BENCH = 1000, KERNEL_WORD, NAMED,
	N_BREAK = 0, N_INTERRUPT, N_LIE, N_FAIL_STARTS, N_ENTRY,
};
#define YOUNG_MS 110   /* an instance that lived this long is started again at once */
#define PATIENCE_NS 10000000000u   /* it is back in under a millisecond, but a virtual CPU may have to wait for a real one */

static int fails;
#define BAD(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); fails++; } while (0)

/* the raw call: prctl() returns an int, and a kernel address needs a long */
static long dom(long op, unsigned long arg) { return syscall(SYS_prctl, PR_RANIX_DOMAIN_TEST, op, arg, 0, 0); }

static uint64_t ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static void ms_sleep(int ms) { struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000 }; while (nanosleep(&t, &t) && errno == EINTR) ; }

static uint64_t cycles(void)
{
#if defined(__x86_64__)
	uint32_t lo, hi;
	__asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
	return (uint64_t)hi << 32 | lo;
#else
	return ns();
#endif
}
static unsigned long per_us;              /* the image times itself with that counter */
static long spin(unsigned us) { return dom(SPIN, per_us << 32 | us); }

/* Between two questions: asleep, so that who starts the domain gets the CPU */
static void moment(void) { nanosleep(&(struct timespec){ 0, 20000 }, NULL); }

/* Wait for the domain to run again. ms it took, or -1; a fresh instance has
 * been asked nothing before. */
static double back(uint64_t since)
{
	long n = -1;
	while (ns() - since < PATIENCE_NS) {
		n = dom(COUNT, 0);
		if (n >= 0 || errno != ENODEV) break;
		moment();
	}
	double ms = (double)(ns() - since) / 1e6;
	if (n < 0) return -1;
	if (n != 1) BAD("the instance after a stop had been asked %ld times before", n - 1);
	return ms;
}

static double times[64];
static int ntimes;

static void broken(const char *what, long op, unsigned long arg, int want)
{
	ms_sleep(YOUNG_MS);
	errno = 0;
	long r = dom(op, arg);
	int e = errno;
	uint64_t t = ns();
	if (r != -1 || e != want) BAD("%s: returned %ld, %s; expected %s", what, r, strerror(e), strerror(want));
	double ms = back(t);
	if (ms < 0) { BAD("%s: the domain did not come back", what); return; }
	if (ntimes < 64) times[ntimes++] = ms;
	if (dom(PING, 41) != 42) BAD("%s: the new instance does not answer", what);
	if (dom(SHARED, 0) != 4950) BAD("%s: the granted memory was not kept", what);
}

static volatile sig_atomic_t alarms;
static void on_alarm(int s) { (void)s; alarms++; }

/* A signal that comes due while the task is inside waits for the way out, and
 * then runs its handler on this program's stack. */
static void signals(void)
{
	struct itimerval it = { { 0, 0 }, { 0, 2000 } };
	signal(SIGALRM, on_alarm);
	alarms = 0;
	setitimer(ITIMER_REAL, &it, NULL);
	long r = spin(8000);
	if (r != 8000) BAD("8 ms inside with a timer set: %ld, %s", r, strerror(errno));
	for (int i = 0; i < 100 && !alarms; i++) ms_sleep(1);
	if (alarms != 1) BAD("the timer's signal came %d times", (int)alarms);
}

#if defined(__x86_64__)
/* The calling program's vector registers across a call that returns and one that
 * is stopped for touching them */
static void vectors(void)
{
	uint64_t in[2] = { 0x1122334455667788u, 0x99aabbccddeeff00u }, out[4];
	long ops[2] = { PING, VECTOR };
	for (int i = 0; i < 2; i++) {
		long r = SYS_prctl;
		register long r10 __asm__("r10") = 0;
		ms_sleep(YOUNG_MS);
		__asm__ volatile("movdqu %2, %%xmm0\n\tmovdqu %2, %%xmm15\n\tsyscall\n\t"
		                 "movdqu %%xmm0, %1\n\tmovdqu %%xmm15, 16+%1"
		                 : "+a"(r), "=m"(out)
		                 : "m"(in), "D"((long)PR_RANIX_DOMAIN_TEST), "S"(ops[i]), "d"(1L), "r"(r10)
		                 : "rcx", "r11", "xmm0", "xmm15", "memory");
		if (memcmp(in, out, 16) || memcmp(in, out + 2, 16)) BAD("operation %ld changed the caller's vector registers", ops[i]);
		if (r != (i ? -EFAULT : 2)) BAD("operation %ld with vector registers live: %ld", ops[i], r);
		if (i && back(ns()) < 0) BAD("not back after a vector register");
	}
}

static long raw(long n, long a, long b, long c)
{
	register long r10 __asm__("r10") = 0;
	__asm__ volatile("syscall" : "+a"(n) : "D"(a), "S"(b), "d"(c), "r"(r10) : "rcx", "r11", "memory");
	return n;
}

/* The calling program's segment registers and the base of its thread area across
 * a call that loads others and returns. Between the call and the last raw() no
 * thread variable is touched: were the base gone, that would be the end. */
static void segments(void)
{
	unsigned long before = 0, after = 0, one = 1;
	unsigned s[4], t[4];
	__asm__ volatile("mov %%ds, %0\n\tmov %%es, %1\n\tmov %%fs, %2\n\tmov %%gs, %3" : "=r"(s[0]), "=r"(s[1]), "=r"(s[2]), "=r"(s[3]));
	raw(SYS_arch_prctl, 0x1003, (long)&before, 0);       /* ARCH_GET_FS */
	long r = raw(SYS_prctl, PR_RANIX_DOMAIN_TEST, SEGMENTS, (long)one);
	__asm__ volatile("mov %%ds, %0\n\tmov %%es, %1\n\tmov %%fs, %2\n\tmov %%gs, %3" : "=r"(t[0]), "=r"(t[1]), "=r"(t[2]), "=r"(t[3]));
	raw(SYS_arch_prctl, 0x1003, (long)&after, 0);
	raw(SYS_arch_prctl, 0x1002, (long)before, 0);        /* ARCH_SET_FS */
	if (r != 2) BAD("a call that loads segment registers: %ld", r);
	if (before != after) BAD("a domain moved the caller's thread area from %#lx to %#lx", before, after);
	for (int i = 0; i < 4; i++)
		if (s[i] != t[i]) BAD("a domain changed the caller's %s from %#x to %#x", (const char *[]){ "ds", "es", "fs", "gs" }[i], s[i], t[i]);
}
#else
static void vectors(void) { }
static void segments(void) { }
#endif

/* Four programs that call in a loop while the domain is stopped again and
 * again: a call answers right or says why not, nothing in between. */
static void crowd(void)
{
	pid_t p[4];
	struct said { unsigned long k; long r; int e, right; } *s = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (s == MAP_FAILED) { BAD("no shared page"); return; }
	for (int i = 0; i < 4; i++)
		if ((p[i] = fork()) == 0) {
			for (unsigned long k = 0; k < 4000; k++) {
				long r = dom(PING, k);
				if (r == (long)k + 1) { s[i].right++; continue; }
				if (r != -1 || errno != ENODEV) { s[i].k = k; s[i].r = r; s[i].e = errno; _exit(2); }
				moment();
			}
			_exit(0);
		}
	for (int i = 0; i < 5; i++) { ms_sleep(YOUNG_MS); dom(UNDEFINED, 0); }
	for (int i = 0; i < 4; i++) {
		int st = -1;
		waitpid(p[i], &st, 0);
		if (st || s[i].right <= 100)
			BAD("caller %d of 4 ended with status %#x, %d right answers; it asked for %lu and got %ld, %s", i, st, s[i].right, s[i].k + 1, s[i].r, strerror(s[i].e));
	}
	munmap(s, 4096);
	uint64_t t = ns();
	while (dom(PING, 1) != 2 && ns() - t < PATIENCE_NS) moment();
	if (dom(PING, 1) != 2) BAD("the domain is gone after the crowd");
}

static int named(uint32_t what, uint32_t n)
{
	struct { char name[24]; uint32_t what, n; } t = { "selftest", what, n };
	return dom(NAMED, (unsigned long)&t) == 0 ? 0 : errno;
}

/* Ended at whatever instruction an interrupt finds it. Then three starts in a
 * row that fail: the fourth comes all the same, after waits of 1, 2 and 4 ms. */
static void anywhere(void)
{
	int e, st = -1;
	pid_t c = fork();
	if (c == 0) for (;;) {
		if (spin(5000) == 5000) continue;
		if (errno != ENODEV) _exit(errno == EFAULT ? 0 : 1);
		moment();
	}
	uint64_t t = ns();
	while ((e = named(N_INTERRUPT, 0)) == EAGAIN && ns() - t < PATIENCE_NS) ;
	if (e) kill(c, SIGKILL);
	waitpid(c, &st, 0);
	if (e || st) BAD("ended by an interrupt: %s, its caller with %#x", strerror(e), st);
	if (back(ns()) < 0) BAD("not back after an interrupt ended it");
	ms_sleep(YOUNG_MS);
	if (named(N_FAIL_STARTS, 3)) BAD("starts that fail: %s", strerror(errno));
	t = ns();
	if ((e = named(N_BREAK, 0)) != EFAULT) BAD("a stray write: %s", strerror(e));
	double ms = back(t);
	if (ms < 7) BAD("three starts that fail: %s after %.1f ms", ms < 0 ? "not back" : "back", ms);
}

/* The CPU refuses the way in, for the entry is no address. The kernel is still in
 * ring 0 then; the fault is the domain's all the same. */
static void refused(void)
{
	ms_sleep(YOUNG_MS);
	int e = named(N_ENTRY, 0);
	if (e) BAD("an entry that is no address: %s", strerror(e));
	else broken("an entry that is no address", PING, 1, EFAULT);
}

/* A program killed while its task is inside takes nothing down with it */
static void killed_inside(void)
{
	pid_t c = fork();
	if (c == 0) for (;;) spin(10000);
	ms_sleep(35);
	kill(c, SIGKILL);
	int st = 0;
	waitpid(c, &st, 0);
	if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGKILL) BAD("the killed caller ended with %#x", st);
	if (dom(PING, 1) != 2) BAD("no answer after a caller was killed inside: %s", strerror(errno));
}

static int cmp(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }

static void report(void)
{
	char b[4096] = "\n";                /* its line, wherever in the list it is */
	int f = open("/proc/domains", O_RDONLY);
	ssize_t n = f < 0 ? -1 : read(f, b + 1, sizeof b - 2);
	if (f >= 0) close(f);
	char *at = strstr(b, "\nselftest ");
	if (at) at[1 + strcspn(at + 1, "\n")] = 0;
	if (!at || !strstr(at, " runs=outside ") || !strstr(at, " state=running ")) BAD("/proc/domains: %zd bytes: %.200s", n, at ? at + 1 : b);
	else printf("%s\n", at + 1);
	double v[25];
	for (int i = 0; i < 25; i++) v[i] = (double)dom(BENCH, 2000) / 2000;
	qsort(v, 25, sizeof *v, cmp);
	printf("in and out: %.0f ns (median of 25 runs of 2000; best %.0f)\n", v[12], v[0]);
	qsort(times, (size_t)ntimes, sizeof *times, cmp);
	if (ntimes) printf("away after a stop: median %.2f ms, worst %.2f ms of %d\n", times[ntimes / 2], times[ntimes - 1], ntimes);
}

int main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	long r = dom(PING, 41);
	if (r == -1 && errno == ENOSYS) { puts("skip: this kernel is built without domains"); puts("OK"); return 0; }
	if (r != 42) { printf("FAIL the first call: %ld, %s (a test kernel? ranix.test_hooks)\n", r, strerror(errno)); return 1; }
	/* the thread the kernel made for it is not this program's child */
	if (waitpid(-1, NULL, WNOHANG) != -1 || errno != ECHILD) BAD("a child this program never made");
	uint64_t t0 = ns(), c0 = cycles();
	ms_sleep(20);
	per_us = (unsigned long)((cycles() - c0) * 1000 / (ns() - t0));

	if (dom(SHARED, 0) != 4950) BAD("the shared page's sum");
	long n = dom(COUNT, 0);
	if (n < 1 || dom(COUNT, 0) != n + 1) BAD("an instance does not keep its own memory between calls");
	if (dom(LOG, 0) != 20) BAD("a log line from inside: %s", strerror(errno));
	long word = dom(KERNEL_WORD, 0);

	broken("read of address 0", READ_NULL, 0, EFAULT);
	broken("read of kernel memory", READ, (unsigned long)word, EFAULT);
	broken("write to kernel memory", WRITE, (unsigned long)word, EFAULT);
	broken("write to this program's memory", WRITE, (unsigned long)&fails, EFAULT);
	broken("write to its own code", WRITE_CODE, 0, EFAULT);
	broken("write to a read-only grant", WRITE_RO, 0, EFAULT);
	broken("running its data", RUN_DATA, 0, EFAULT);
	broken("an undefined instruction", UNDEFINED, 0, EFAULT);
	broken("a privileged instruction", PRIVILEGED, 0, EFAULT);
	broken("an I/O port", PORT_IO, 0, EFAULT);
	broken("division by zero", DIVIDE, 0, EFAULT);
	broken("running off its stack", RECURSE, 0, EFAULT);
	broken("a system call of the programs'", BAD_CALL, 0, EFAULT);
	broken("a loop without end", LOOP, 0, ETIME);
	/* what counts is the time the CPU was this task's: under a busy host far less than what passes */
	broken("a call of two seconds", SPIN, per_us << 32 | 2000000, ETIME);

	vectors();
	segments();
	signals();
	crowd();
	anywhere();
	refused();
	killed_inside();
	report();
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
