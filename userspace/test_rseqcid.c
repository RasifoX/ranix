/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* rseq mm_cid and a broken rseq area, as Linux does them.
 * mm_cid (Linux 6.3 and later, AT_RSEQ_FEATURE_SIZE >= 28) is a small
 * per-process concurrency id, not the CPU number: a single thread sees 0 on any
 * CPU, and threads running at the same time see different ids below their
 * number. Registration clears rseq_cs. A bad rseq_cs descriptor found on the
 * way back to user mode is a forced SIGSEGV (si_code SI_KERNEL) the task can
 * catch, and a tracer sees it first and may repair the area. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/auxv.h>
#include <sys/wait.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <stdlib.h>

#ifndef SYS_rseq
#define SYS_rseq 334
#endif
#ifndef AT_RSEQ_FEATURE_SIZE
#define AT_RSEQ_FEATURE_SIZE 27
#endif
#define SIG 0x53053053u

struct rseq_area {
	uint32_t cpu_id_start;
	uint32_t cpu_id;
	uint64_t rseq_cs;
	uint32_t flags;
	uint32_t node_id;
	uint32_t mm_cid;
	char     pad[4];
} __attribute__((aligned(32)));

struct rseq_desc {
	uint32_t version, flags;
	uint64_t start_ip, post_commit_offset, abort_ip;
} __attribute__((aligned(32)));

static struct rseq_area area, tarea[2];
static struct rseq_desc bad_cs = { 1, 0, 0, 0, 0 };   /* version 1: invalid */
static int fails;

static long rseq(void *a, uint32_t len, int flags, uint32_t sig)
{
	return syscall(SYS_rseq, a, len, flags, sig);
}

static void fail(const char *what, long v)
{
	printf("FAIL %s: %ld\n", what, v);
	fails++;
}

static int pin(int cpu)
{
	cpu_set_t s;
	CPU_ZERO(&s);
	CPU_SET(cpu, &s);
	return sched_setaffinity(0, sizeof(s), &s);
}

static volatile int ready, go;
static volatile uint32_t seen[2];

static void *worker(void *arg)
{
	int i = (int)(intptr_t)arg;
	long n = sysconf(_SC_NPROCESSORS_ONLN);
	pin((int)(n - 1 - i));
	if (rseq(&tarea[i], 32, 0, SIG)) { seen[i] = 1000; return NULL; }
	__atomic_add_fetch(&ready, 1, __ATOMIC_SEQ_CST);
	while (!go) sched_yield();
	/* both run now, each on its own CPU: read the id while the other spins too */
	for (volatile long k = 0; k < 20000000; k++) ;
	seen[i] = tarea[i].mm_cid;
	__atomic_add_fetch(&ready, 1, __ATOMIC_SEQ_CST);
	while (ready < 4) ;
	rseq(&tarea[i], 32, 1, SIG);
	return NULL;
}

static void test_cid(void)
{
	long n = sysconf(_SC_NPROCESSORS_ONLN);
	if (getauxval(AT_RSEQ_FEATURE_SIZE) < 28 || n < 2) {
		printf("mm_cid: not filled by this kernel or one CPU, skipped\n");
		return;
	}
	/* one thread, on the last CPU: id 0, though the CPU is not 0 */
	pin((int)(n - 1));
	if (rseq(&area, 32, 0, SIG)) { fail("register", errno); return; }
	sched_yield();
	if (area.cpu_id != (uint32_t)(n - 1)) fail("cpu_id", area.cpu_id);
	if (area.mm_cid != 0) fail("mm_cid of a single thread", area.mm_cid);
	rseq(&area, 32, 1, SIG);

	/* two threads running together: two ids, 0 and 1 */
	pthread_t t[2];
	for (int i = 0; i < 2; i++) pthread_create(&t[i], NULL, worker, (void *)(intptr_t)i);
	while (ready < 2) sched_yield();
	go = 1;
	for (int i = 0; i < 2; i++) pthread_join(t[i], NULL);
	if (seen[0] > 1 || seen[1] > 1 || seen[0] == seen[1])
		fail("mm_cid of two running threads", (long)seen[0] * 100 + seen[1]);
}

static void on_segv(int s) { (void)s; _exit(42); }

/* the child: a SIGSEGV handler, then an area whose rseq_cs is invalid */
static void bad_area_child(int traced)
{
	if (traced) {
		ptrace(PTRACE_TRACEME, 0, 0, 0);
		raise(SIGSTOP);
	}
	signal(SIGSEGV, on_segv);
	/* junk left in rseq_cs is cleared by the registration, not an error */
	area.rseq_cs = (uint64_t)(uintptr_t)&bad_cs;
	if (rseq(&area, 32, 0, SIG)) _exit(5);
	if (area.rseq_cs) _exit(6);
	/* set afterwards, it is found on the way back from the next sleep */
	area.rseq_cs = (uint64_t)(uintptr_t)&bad_cs;
	for (int i = 0; i < 100; i++) usleep(1000);
	_exit(7);   /* not reached */
}

static void test_bad_area(void)
{
	/* untraced: the handler runs (the area is still bad, so its own delivery
	 * leaves another SIGSEGV pending, held back by the handler's mask) */
	pid_t c = fork();
	if (c == 0) bad_area_child(0);
	int st = 0;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st) != 42) fail("untraced status", st);

	/* traced: the tracer sees the SIGSEGV, repairs the area, and the handler runs */
	c = fork();
	if (c == 0) bad_area_child(1);
	waitpid(c, &st, 0);
	if (!WIFSTOPPED(st) || WSTOPSIG(st) != SIGSTOP) { fail("first stop", st); kill(c, SIGKILL); waitpid(c, NULL, 0); return; }
	ptrace(PTRACE_CONT, c, 0, 0);
	waitpid(c, &st, 0);
	if (!WIFSTOPPED(st) || WSTOPSIG(st) != SIGSEGV) {
		fail("no SIGSEGV stop for a bad area (the task was ended outright)", st);
		if (!WIFEXITED(st) && !WIFSIGNALED(st)) { kill(c, SIGKILL); waitpid(c, NULL, 0); }
		return;
	}
	siginfo_t si;
	memset(&si, 0, sizeof(si));
	if (ptrace(PTRACE_GETSIGINFO, c, 0, &si) || si.si_code != 0x80)
		fail("si_code (SI_KERNEL)", si.si_code);
	errno = 0;
	if (ptrace(PTRACE_POKEDATA, c, (void *)&area.rseq_cs, 0)) fail("poke", errno);
	ptrace(PTRACE_CONT, c, 0, SIGSEGV);
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st) != 42) fail("handler after the repair", st);
}

/* glibc 2.35 and later registers its own area for every thread, so ours would
 * be EINVAL; run again with glibc's registration turned off (musl has none) */
extern const unsigned int __rseq_size __attribute__((weak));

int main(int argc, char **argv)
{
	(void)argc;
	if (&__rseq_size && __rseq_size && !getenv("RANIX_RSEQ_OWN")) {
		setenv("GLIBC_TUNABLES", "glibc.pthread.rseq=0", 1);
		setenv("RANIX_RSEQ_OWN", "1", 1);
		execv("/proc/self/exe", argv);
		fail("re-exec without glibc's area", errno);
		return 1;
	}
	setvbuf(stdout, NULL, _IONBF, 0);
	test_bad_area();
	test_cid();
	if (fails) return 1;
	printf("OK\n");
	return 0;
}
