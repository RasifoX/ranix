/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A dying task is taken apart with interrupts on, however it dies.
 * Giving back a large address space takes long, and closing a file may wait for
 * a lock or a disk. exit(2) did it with interrupts on; a task that ended on its
 * way back to user mode (a signal, a fault, another thread's exit_group) did it
 * with them off, its core file included, and its CPU took no timer interrupt
 * until it was gone.
 *
 * Each case ends a child that has many pages mapped and is pinned to one CPU,
 * and counts that CPU's timer interrupts (/proc/interrupts) from the end's cause
 * to the reap. _exit() sets the measure: the mappings double until taking them
 * apart sees REF interrupts, and that is so many a ms. Every other end must see
 * them at half that rate at least; with interrupts off it sees the one that
 * waited. A core file adds time to an end by SIGQUIT (it has a header for each
 * mapping, and there are many): the interrupts must grow with it at that rate.
 *
 * The ticks that land there are the kernel's time, not the program's: a child
 * that slept until it was killed has more system time than user time. */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define REF    16
#define CHUNK  (4u << 20)      /* one mapping: 1024 pages of one memfd */
#define MAX_CHUNKS 4096
#define NO_ROOM 99
#define CORE_MAPS 60000
#define CORE_DIR  "/tmp/exitirq"

enum { EXIT, KILL_SLEEPING, KILL_RUNNING, FAULT, GROUP_EXIT, SECCOMP, INT80, NCASES };
static const char *names[NCASES] = { "exit", "kill-sleeping", "kill-running", "fault",
	"group-exit", "seccomp-strict", "exit-int80" };

static int cpu, memfd;
static struct rusage used;     /* by the last child reaped */
static double took;            /* ms, from its end's cause to its reap */

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static void pin(int c)
{
	cpu_set_t s;
	CPU_ZERO(&s);
	CPU_SET(c, &s);
	sched_setaffinity(0, sizeof s, &s);
}

/* the timer interrupts cpu has taken: the lines of /proc/interrupts that say so */
static long irqs(void)
{
	static char buf[1 << 17];
	int fd = open("/proc/interrupts", O_RDONLY);
	size_t n = 0;
	for (ssize_t r; fd >= 0 && (r = read(fd, buf + n, sizeof buf - 1 - n)) > 0; ) n += (size_t)r;
	if (fd >= 0) close(fd);
	buf[n] = 0;

	char *line = strtok(buf, "\n"), want[16];
	int col = -1, k = 0;
	snprintf(want, sizeof want, "CPU%d", cpu);
	for (char *s = line; s && *s; k++) {
		s += strspn(s, " \t");
		size_t l = strcspn(s, " \t");
		if (l == strlen(want) && !strncmp(s, want, l)) col = k;
		s += l;
	}
	if (col < 0) return -1;
	long sum = 0;
	while ((line = strtok(NULL, "\n"))) {
		char *s = strchr(line, ':'), *e;
		if (!s || !strcasestr(line, "timer")) continue;
		s++;
		for (k = 0; k <= col; k++, s = e) {
			long v = strtol(s, &e, 10);
			if (e == s) break;      /* ERR and MIS have one number for all */
			if (k == col) sum += v;
		}
	}
	return sum;
}

static void *sleeper(void *a)
{
	for (;;) pause();
	return a;
}

static void child(int how, int chunks, int ready, int go)
{
	struct rlimit none = { 0, 0 };
	setrlimit(RLIMIT_CORE, &none);
	pin(cpu);
	for (int i = 0; i < chunks; i++) {
		volatile char *p = mmap(NULL, CHUNK, PROT_READ, MAP_SHARED, memfd, 0);
		if (p == MAP_FAILED) _exit(NO_ROOM);
		for (size_t a = 0; a < CHUNK; a += 4096) (void)p[a];
	}
	char *none_page = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	pthread_t t;
	if (how == GROUP_EXIT) pthread_create(&t, NULL, sleeper, NULL);

	char c = 0;
	(void)!write(ready, &c, 1);
	if (how == KILL_RUNNING) for (;;) __asm__ volatile("");
	(void)!read(go, &c, 1);
	switch (how) {
	case FAULT:      *(volatile char *)none_page = 1; break;
	case GROUP_EXIT: syscall(SYS_exit_group, 0); break;
	case SECCOMP:    prctl(PR_SET_SECCOMP, 1, 0, 0, 0); syscall(SYS_getpid); break;
	case INT80:
#ifdef __x86_64__
	{	/* 1 is the 32-bit ABI's exit. A kernel that takes the 64-bit
		 * numbers here reads a write to no file, and 60 as the exit. */
		long r;
		__asm__ volatile("int $0x80" : "=a"(r) : "a"(1L), "b"(0L), "c"(0L), "d"(0L), "D"(-1L), "S"(0L)
		                 : "memory", "r8", "r9", "r10", "r11");
		__asm__ volatile("int $0x80" : "=a"(r) : "a"(60L), "D"(0L)
		                 : "memory", "rcx", "r8", "r9", "r10", "r11");
	}
#endif
		break;
	}
	_exit(0);
}

/* End a child with that many chunks mapped; the interrupts cpu took meanwhile */
static long run(int how, int chunks, int *st)
{
	int ready[2], go[2];
	char c;
	if (pipe(ready) || pipe(go)) return -1;
	fflush(stdout);
	pid_t p = fork();
	if (p == 0) {
		close(ready[0]);
		close(go[1]);
		child(how, chunks, ready[1], go[0]);
	}
	close(ready[1]);
	close(go[0]);
	(void)!read(ready[0], &c, 1);      /* the end of the pipe, if it had no room */
	long a = irqs();
	took = now();
	if (how == KILL_SLEEPING || how == KILL_RUNNING) kill(p, SIGKILL);
	else (void)!write(go[1], &c, 1);
	*st = 0;
	wait4(p, st, 0, &used);
	took = now() - took;
	long b = irqs();
	close(ready[0]);
	close(go[1]);
	return a < 0 ? -1 : b - a;
}

static int ended_as_told(int how, int st)
{
	switch (how) {
	case KILL_SLEEPING: case KILL_RUNNING: case SECCOMP:
		return WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL;
	case FAULT: return WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV;
	case INT80:      /* or no such entry: the instruction faults */
		return (WIFEXITED(st) && WEXITSTATUS(st) == 0) || (WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV);
	default: return WIFEXITED(st) && WEXITSTATUS(st) == 0;
	}
}

/* _exit()'s interrupts a ms. A busy host adds some and takes some away: the
 * lowest of n, and of what was measured before. */
static double measure(int chunks, int n, double rate)
{
	int st;
	while (n--) {
		double r = run(EXIT, chunks, &st) / took;
		if (r < rate) rate = r;
	}
	return rate;
}

/* A child on the measured CPU with CORE_MAPS mappings of a page each, ended by
 * SIGQUIT, with a core file or without. The interrupts from that to its reap. */
static long run_core(int core, int *st)
{
	pid_t p = fork();
	if (p == 0) {
		struct rlimit r = { core ? RLIM_INFINITY : 0, core ? RLIM_INFINITY : 0 };
		setrlimit(RLIMIT_CORE, &r);
		pin(cpu);
		char *m = mmap(NULL, CORE_MAPS * 4096L, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (m == MAP_FAILED || chdir(CORE_DIR)) _exit(NO_ROOM);
		for (long i = 1; i < CORE_MAPS; i += 2)
			if (mprotect(m + i * 4096, 4096, PROT_NONE)) _exit(NO_ROOM);
		raise(SIGSTOP);
		for (;;) pause();
	}
	waitpid(p, st, WUNTRACED);
	if (!WIFSTOPPED(*st)) return -1;
	long a = irqs();
	took = now();
	kill(p, SIGQUIT);
	kill(p, SIGCONT);
	waitpid(p, st, 0);
	took = now() - took;
	long b = irqs();
	DIR *d = opendir(CORE_DIR);
	for (struct dirent *e; d && (e = readdir(d)); ) unlinkat(dirfd(d), e->d_name, 0);
	if (d) closedir(d);
	return b - a;
}

/* rate: the interrupts a ms brings to this CPU. 1: a core file is written with
 * them off. */
static int core_case(double rate)
{
	double more;           /* ms the core files took */
	long got;              /* interrupts they brought */
	int st = 0, told, ok, tries = 0;
	mkdir(CORE_DIR, 0700);
	do {                   /* again if few came, as below */
		more = got = 0;
		for (int i = 0; i < 12 && more * rate < REF; i++) {
			long bare = run_core(0, &st);
			double t = took;
			if (bare < 0) break;
			got += run_core(1, &st) - bare;
			more += took - t;
			if (!WIFSIGNALED(st) || !WCOREDUMP(st)) break;
		}
		told = WIFSIGNALED(st) && WTERMSIG(st) == SIGQUIT;
		ok = told && more * rate >= REF / 2 && got * 2 >= more * rate;
	} while (!ok && told && WCOREDUMP(st) && ++tries < 3);
	rmdir(CORE_DIR);
	if (told && !WCOREDUMP(st)) { puts("skip core file: none is written here"); return 0; }
	printf("%s core file: %ld interrupts, %.0f are due in %.0f ms\n", ok ? "ok  " : "FAIL", got, more * rate, more);
	if (!told) printf("     status %x\n", st);
	return !ok;
}

static long ms(struct timeval t) { return t.tv_sec * 1000L + t.tv_usec / 1000; }

int main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGPIPE, SIG_IGN);
	cpu_set_t s;
	CPU_ZERO(&s);
	sched_getaffinity(0, sizeof s, &s);
	int first = -1;
	for (int i = 0; i < CPU_SETSIZE; i++)
		if (CPU_ISSET(i, &s)) { if (first < 0) first = i; cpu = i; }
	pin(first);     /* the parent apart from the child's CPU, where there are two */

	memfd = (int)syscall(SYS_memfd_create, "exitirq", 0u);
	char *m = memfd >= 0 && ftruncate(memfd, CHUNK) == 0
	        ? mmap(NULL, CHUNK, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, 0) : MAP_FAILED;
	if (m == MAP_FAILED) { puts("FAIL: no memfd"); return 1; }
	memset(m, 1, CHUNK);

	int chunks = 32, st, fails = 0;
	long ref;
	double rate;
	for (;; chunks *= 2) {
		ref = run(EXIT, chunks, &st);
		if ((ref >= REF && took >= 15) || chunks >= MAX_CHUNKS) break;
		if (WIFEXITED(st) && WEXITSTATUS(st) == NO_ROOM) break;
	}
	if (ref < REF || !ended_as_told(EXIT, st)) {
		printf("FAIL: no measure: %ld interrupts, status %x\n", ref, st);
		return 1;
	}
	rate = measure(chunks, 2, ref / took);
	printf("exit: %d pages, %.2f interrupts a ms on cpu%d\n", chunks * (int)(CHUNK / 4096), rate, cpu);
	for (int how = EXIT + 1; how < NCASES; how++) {
		long got;
		double due;
		int told, tries = 0;
		for (;;) {
			got = run(how, chunks, &st);
			due = took * rate;
			told = ended_as_told(how, st);
			if (!told || got * 2 >= due || ++tries == 3) break;
			rate = measure(chunks, 1, rate);
		}
		int ok = told && due >= REF / 4 && got * 2 >= due;
		printf("%s %s: %ld interrupts, %.0f are due in %.0f ms%s\n", ok ? "ok  " : "FAIL", names[how], got, due, took, told ? "" : ", wrong end");
		if (!told) printf("     status %x\n", st);
		if (!ok) fails++;
		if (how == KILL_SLEEPING) {
			ok = ms(used.ru_stime) * 4 >= ms(used.ru_utime);   /* faults and the end are the kernel's: more than a fourth, however fast they get */
			printf("%s its time: %ld ms system, %ld ms user\n", ok ? "ok  " : "FAIL",
			       ms(used.ru_stime), ms(used.ru_utime));
			if (!ok) fails++;
		}
	}
	fails += core_case(rate);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
