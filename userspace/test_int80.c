/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A system call made with int $0x80 is the call the syscall instruction makes:
 *   filtered a seccomp filter sees the same number;
 *   long     interrupts are on while it runs: in a long read its CPU takes
 *            timer interrupts at the rate it does in the same read by the syscall
 *            instruction (half is enough);
 *   shared   a task that makes nothing but such calls still shares its CPU.
 * The numbers are the 64-bit ones, or the 32-bit ABI's on a kernel that has it
 * (Linux): asked first. x86-64 only; elsewhere there is nothing to ask. */
#define _GNU_SOURCE
#include <stdio.h>
#include <unistd.h>

#ifdef __x86_64__
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>

#define REF   32
#define CHUNK (4L << 20)
#define ROOM  (1L << 30)
#define LOW   ((void *)0x60000000)     /* past the heap, which starts in the first GB, and below 4 GB */
#define PIECE (256L << 10)

static int abi32;      /* the entry takes the 32-bit ABI's numbers and registers */

/* the call by its 64-bit number and by its 32-bit one, whichever is spoken here */
static long int80(long n64, long n32, long a, long b, long c)
{
	long r;
	if (abi32)
		__asm__ volatile("int $0x80" : "=a"(r) : "a"(n32), "b"(a), "c"(b), "d"(c)
		                 : "memory", "r8", "r9", "r10", "r11");
	else
		__asm__ volatile("int $0x80" : "=a"(r) : "a"(n64), "D"(a), "S"(b), "d"(c)
		                 : "memory", "rcx", "r8", "r9", "r10", "r11");
	return abi32 ? (int)r : r;
}
#define GETPID32 20
static long pid80(void) { return int80(SYS_getpid, GETPID32, 0, 0, 0); }
static long read80(int fd, void *p, long n) { return int80(SYS_read, 3, fd, (long)p, n); }

static void pin(int c)
{
	cpu_set_t s;
	CPU_ZERO(&s);
	CPU_SET(c, &s);
	sched_setaffinity(0, sizeof s, &s);
}

/* the timer interrupts cpu 0 has taken: the first column of /proc/interrupts */
static long irqs(void)
{
	static char buf[1 << 17];
	int fd = open("/proc/interrupts", O_RDONLY);
	size_t n = 0;
	for (ssize_t r; fd >= 0 && (r = read(fd, buf + n, sizeof buf - 1 - n)) > 0; ) n += (size_t)r;
	if (fd >= 0) close(fd);
	buf[n] = 0;
	long sum = 0;
	strtok(buf, "\n");
	for (char *l; (l = strtok(NULL, "\n")); )
		if (strcasestr(l, "timer") && (l = strchr(l, ':'))) sum += strtol(l + 1, NULL, 10);
	return sum;
}

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

/* 0: no such entry here (the instruction faults) */
static int ask_abi(void)
{
	pid_t p = fork();
	if (p == 0) {
		signal(SIGSEGV, SIG_DFL);
		if (pid80() == getpid()) _exit(1);
		abi32 = 1;
		_exit(pid80() == getpid() ? 2 : 3);
	}
	int st;
	waitpid(p, &st, 0);
	if (!WIFEXITED(st)) return 0;
	abi32 = WEXITSTATUS(st) == 2;
	return WEXITSTATUS(st);
}

struct bpf_insn { unsigned short code; unsigned char jt, jf; unsigned int k; };
struct bpf_prog { unsigned short len; struct bpf_insn *insn; };

static int filtered(void)
{
	pid_t p = fork();
	if (p == 0) {
		struct bpf_insn f[] = {
			{ 0x20, 0, 0, 4 },                                  /* the call's architecture */
			{ 0x15, 0, 3, abi32 ? 0x40000003u : 0xc000003eu },  /* i386 or x86-64 */
			{ 0x20, 0, 0, 0 },                                  /* its number */
			{ 0x15, 0, 1, abi32 ? GETPID32 : SYS_getpid },
			{ 0x06, 0, 0, 0x00050000u | 77 },                   /* getpid: errno 77 */
			{ 0x06, 0, 0, 0x7fff0000u },                        /* any other: allowed */
		};
		struct bpf_prog prog = { 6, f };
		prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
		if (prctl(PR_SET_SECCOMP, 2, &prog)) _exit(2);
		_exit(pid80() == -77 ? 0 : 1);
	}
	int st;
	waitpid(p, &st, 0);
	printf("%s filtered: status %x\n", st ? "FAIL" : "ok  ", st);
	return st != 0;
}

static int long_call(void)
{
	/* the buffer: one piece of memory mapped over and over, below 4 GB */
	int m = (int)syscall(SYS_memfd_create, "int80", 0u), z = open("/dev/zero", O_RDONLY);
	char *b = mmap(LOW, ROOM, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (m < 0 || z < 0 || ftruncate(m, CHUNK) || b == MAP_FAILED || (abi32 && (unsigned long)b >> 32)) {
		printf("FAIL long: no buffer (memfd %d, /dev/zero %d, %p)\n", m, z, (void *)b);
		return 1;
	}
	for (long o = 0; o < ROOM; o += CHUNK)
		if (mmap(b + o, CHUNK, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, m, 0) == MAP_FAILED) return 1;
	cpu_set_t all;
	sched_getaffinity(0, sizeof all, &all);
	pin(0);
	long n = CHUNK, got;
	double ms, due = 0, rate = 0;
	for (int more = 2; more; ) {
		long a = irqs();
		ms = now();
		if (read(z, b, n) != n) { puts("FAIL long: a short read"); return 1; }
		ms = now() - ms;
		got = irqs() - a;
		if (!rate && (got < REF || ms < 30) && n < ROOM) { n *= 2; continue; }
		if (!rate) rate = got / ms;                      /* the lowest of three: a busy host adds some */
		else { more--; if (got / ms < rate) rate = got / ms; }
	}
	int ok = 0;
	for (int i = 0; i < 3 && !ok; i++) {
		long a = irqs(), r;
		ms = now();
		r = read80(z, b, n);
		ms = now() - ms;
		got = irqs() - a;
		if (r != n) { printf("FAIL long: read %ld of %ld\n", r, n); return 1; }
		due = ms * rate;
		ok = due >= REF / 8 && got * 2 >= due;
	}
	munmap(b, ROOM);
	sched_setaffinity(0, sizeof all, &all);
	printf("%s long: %ld interrupts in a read of %ld MB, %.0f are due in %.0f ms\n", ok ? "ok  " : "FAIL", got, n >> 20, due, ms);
	return !ok;
}

static int shared(void)
{
	pid_t p = fork();
	if (p == 0) {
		char *b = mmap(LOW, PIECE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		int z = open("/dev/zero", O_RDONLY);
		pin(0);
		while (read80(z, b, PIECE) == PIECE) ;
		_exit(1);
	}
	pid_t q = fork();
	if (q == 0) { pin(0); for (;;) __asm__ volatile(""); }
	usleep(100000);
	clockid_t cq;
	struct timespec c0, c1;
	clock_getcpuclockid(q, &cq);
	clock_gettime(cq, &c0);
	double wall = now();
	usleep(1000000);
	clock_gettime(cq, &c1);
	wall = now() - wall;
	kill(p, SIGKILL);
	kill(q, SIGKILL);
	int st;
	waitpid(q, &st, 0);
	waitpid(p, &st, 0);
	double had = (c1.tv_sec - c0.tv_sec) * 1e3 + (c1.tv_nsec - c0.tv_nsec) / 1e6;
	int ok = had >= wall / 4 && WIFSIGNALED(st);
	printf("%s shared: the other task had %.0f%% of the CPU%s\n", ok ? "ok  " : "FAIL", 100 * had / wall,
	       WIFSIGNALED(st) ? "" : ", a read failed");
	return !ok;
}

int main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	int spoken = ask_abi(), fails = 0;
	if (!spoken) { puts("skip: no int $0x80 here"); puts("OK"); return 0; }
	if (spoken == 3) { puts("FAIL: getpid by neither number"); return 1; }
	printf("int $0x80 takes the %s numbers\n", abi32 ? "32-bit" : "64-bit");
	fails += long_call();
	fails += shared();
	fails += filtered();
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
#else
int main(void) { puts("OK"); return 0; }
#endif
