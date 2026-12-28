// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A mapping moves (mremap) while everything goes on: three threads count in every
 * page of it, one sends its pages out to swap, one changes the rights of a part and
 * gives them back, one forks, and where there is swap another process takes more
 * memory than is free. A store lands or is refused (SIGSEGV: the address is gone), and
 * one that landed is there afterwards, wherever the mapping is; a child has all of
 * the mapping, in one place, and what it holds does not change under it. Private
 * and shared memory and large pages, addresses alike and unlike modulo 2 MB.
 * Usage: test_mremaprace [DIR [SECONDS [WITHOUT]]], WITHOUT some of m(oves), p(ageout),
 * r(ights), f(orks) and the h(og). FAIL lines, then OK. Linux agrees. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PG      4096UL
#define MB2     (2UL << 20)
#define RW      (PROT_READ | PROT_WRITE)
#define PAGES   1300
#define WRITERS 3
#define ROOMS   4

static char *spot[ROOMS];                 /* where the mapping may be */
static char *_Atomic cur;                /* where it is */
static uint32_t held[WRITERS][PAGES];     /* what each writer stored last */
static volatile int stop;
static const char *without = "";
#define ON(c) (!strchr(without, c))
static int fails, shared_now;
static long moves, stores, refused, forks, nomem;
#define CHECK(c, ...) do { if (!(c) && fails++ < 20) { printf("FAIL " __VA_ARGS__); putchar('\n'); fflush(stdout); } } while (0)

static __thread sigjmp_buf env;
static __thread volatile int guarded;
static void on_segv(int s, siginfo_t *i, void *u)
{
	(void)u;
	if (guarded) siglongjmp(env, s);
	char m[80];
	(void)!write(1, m, (size_t)snprintf(m, sizeof m, "FAIL signal %d at %p\n", s, i->si_addr));
	signal(s, SIG_DFL);
}

static uint32_t *slot(char *base, int page, int w) { return (uint32_t *)(base + (size_t)page * PG) + (page * 7 + w * 330) % 1000; }

static void *writer(void *a)
{
	int w = (int)(intptr_t)a;
	uint64_t x = 88172645463325252u + (uint64_t)w;
	while (!stop) {
		x ^= x << 13; x ^= x >> 7; x ^= x << 17;
		volatile int page = (int)(x % PAGES);
		for (volatile int k = 0; k < 20 && page < PAGES; k++, page++) {
			for (;;) {
				guarded = 1;
				if (!sigsetjmp(env, 0)) {
					volatile uint32_t *s = slot(cur, page, w);
					uint32_t v = *s;
					if (v != held[w][page]) CHECK(0, "writer %d page %d: %u is there, %u was stored", w, page, v, held[w][page]);
					*s = held[w][page] + 1;
					held[w][page]++;
					guarded = 0;
					__atomic_fetch_add(&stores, 1, __ATOMIC_RELAXED);
					break;
				}
				__atomic_fetch_add(&refused, 1, __ATOMIC_RELAXED);
				if (stop) return NULL;
			}
			if (fails) return NULL;
		}
	}
	return NULL;
}

static void *pager(void *a)
{
	(void)a;
	while (!stop && ON('p')) { madvise(cur, PAGES * PG, 21 /* PAGEOUT */); usleep(2000); }
	return NULL;
}

static void *rights(void *a)
{
	(void)a;
	/* shared memory stays in the pieces mprotect cut on some kernels, and pieces do not move */
	while (!stop && !shared_now && ON('r')) {
		char *c = cur;
		mprotect(c + 300 * PG, 400 * PG, PROT_READ);
		mprotect(c + 300 * PG, 400 * PG, RW);
		usleep(500);
	}
	return NULL;
}

/* the child: 0, or what is wrong */
static int child_looks(int shared)
{
	int at = -1, n = 0;
	for (int r = 0; r < ROOMS; r++) {
		volatile int here = 0;
		for (volatile int p = 0; p < PAGES; p++) {
			guarded = 1;
			if (!sigsetjmp(env, 0)) { (void)*(volatile char *)(spot[r] + (size_t)p * PG); here++; }
			guarded = 0;
			if (p == 3 && !here) break;
		}
		if (here) { n++; at = r; if (here != PAGES) return 1; }
	}
	if (n != 1) return 2;
	if (shared) return 0;
	static uint32_t seen[WRITERS][PAGES];
	for (int again = 0; again < 2; again++) {
		for (int w = 0; w < WRITERS; w++)
			for (int p = 0; p < PAGES; p++) {
				uint32_t v = *slot(spot[at], p, w);
				if (again ? v != seen[w][p] : v != held[w][p] && v != held[w][p] + 1) return 3 + again;
				seen[w][p] = v;
			}
		usleep(3000);
	}
	if (mprotect(spot[at], PAGES * PG, RW)) return 5;                 /* the fork may have come between two of rights()' */
	for (int p = 0; p < PAGES; p++) *slot(spot[at], p, 0) = 0xdead;   /* its own: the parent must not see it */
	return 0;
}


static void *forker(void *a)
{
	(void)a;
	while (!stop && ON('f')) {
		pid_t c = fork();
		if (!c) _exit(child_looks(shared_now));
		int st = 0;
		if (c < 0) { usleep(1000); continue; }
		waitpid(c, &st, 0);
		if (WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL) continue;     /* memory ran out */
		CHECK(WIFEXITED(st) && !WEXITSTATUS(st), "a child: status %x", st);
		__atomic_fetch_add(&forks, 1, __ATOMIC_RELAXED);
		usleep(3000);
	}
	return NULL;
}

static long meminfo(const char *key)
{
	char l[128]; long n = -1;
	FILE *f = fopen("/proc/meminfo", "r");
	while (f && fgets(l, sizeof l, f)) if (!strncmp(l, key, strlen(key))) sscanf(l + strlen(key), ": %ld", &n);
	if (f) fclose(f);
	return n;
}

/* 0: no swap; 1: there was some; 2: there is now, on zram0 */
static int swap_on(void)
{
	static uint8_t h[PG];
	uint32_t v = 1, last = (96u << 20) / PG - 1;
	memcpy(h + 1024, &v, 4); memcpy(h + 1028, &last, 4); memcpy(h + PG - 10, "SWAPSPACE2", 10);
	char l[256];
	FILE *f = fopen("/proc/swaps", "r");
	int lines = 0;
	while (f && fgets(l, sizeof l, f)) lines++;
	if (f) fclose(f);
	if (lines > 1) return 1;                 /* there is some already */
	int fd = open("/sys/block/zram0/disksize", O_WRONLY);
	if (fd < 0) return 0;
	(void)!write(fd, "96M", 3); close(fd);
	fd = open("/dev/zram0", O_RDWR);
	if (fd < 0 || pwrite(fd, h, PG, 0) != (ssize_t)PG) return 0;
	close(fd);
	return syscall(SYS_swapon, "/dev/zram0", 0) ? 0 : 2;
}

/* what swap_on (r) turned on goes: all that is out comes back in first */
static void swap_off(int r)
{
	if (r != 2) return;
	CHECK(!syscall(SYS_swapoff, "/dev/zram0"), "swapoff: %s", strerror(errno));
	int fd = open("/sys/block/zram0/reset", O_WRONLY);
	if (fd >= 0) { (void)!write(fd, "1", 1); close(fd); }
}

/* more memory than is free, again and again: other pages have to go out */
static pid_t hog(void)
{
	pid_t c = fork();
	if (c) return c;
	int fd = open("/proc/self/oom_score_adj", O_WRONLY);
	if (fd >= 0) { (void)!write(fd, "1000", 4); close(fd); }
	for (;;) {
		size_t n = ((size_t)meminfo("MemAvailable") << 10) + (24UL << 20);
		char *p = mmap(NULL, n, RW, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (p != MAP_FAILED) { for (size_t i = 0; i < n; i += PG) p[i] = 1; munmap(p, n); }
		usleep(50000);
	}
}

static int64_t now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000LL + t.tv_nsec / 1000000; }

static void run(const char *what, int kind, int64_t ms, int swap)
{
	size_t n = PAGES * PG;
	memset(held, 0, sizeof held);
	moves = stores = refused = forks = nomem = 0; stop = 0; shared_now = kind == 1;
	for (int r = 0; r < ROOMS; r++) munmap(spot[r], n);
	char *m = mmap(spot[0], n, RW, MAP_FIXED | MAP_ANONYMOUS | (kind == 1 ? MAP_SHARED : MAP_PRIVATE), -1, 0);
	if (m != spot[0]) { CHECK(0, "%s: mmap %s", what, strerror(errno)); return; }
	if (kind == 2) { madvise(m, n, 14 /* HUGEPAGE */); memset(m, 0, n); madvise(m, n, 25 /* COLLAPSE */); }
	cur = m;
	pid_t h = swap && ON('h') ? hog() : 0;
	pthread_t t[WRITERS + 3];
	for (int i = 0; i < WRITERS; i++) pthread_create(&t[i], NULL, writer, (void *)(intptr_t)i);
	pthread_create(&t[WRITERS], NULL, pager, NULL);
	pthread_create(&t[WRITERS + 1], NULL, rights, NULL);
	pthread_create(&t[WRITERS + 2], NULL, forker, NULL);
	int at = 0;
	for (int64_t end = now_ms() + ms; now_ms() < end && !fails; ) {
		if (!ON('m')) { usleep(1000); continue; }
		int to = (at + 1 + (int)(moves % (ROOMS - 1))) % ROOMS;
		char *q = mremap(spot[at], n, n, MREMAP_MAYMOVE | MREMAP_FIXED, spot[to]);
		if (q == MAP_FAILED && errno == ENOMEM) { nomem++; usleep(100); continue; }
		/* the mapping may be in pieces for a moment, by its rights: Linux moves one (EFAULT, or EINVAL) */
		if (q == MAP_FAILED && (errno == EFAULT || errno == EINVAL)) { usleep(10); continue; }
		CHECK(q == spot[to], "%s: move %ld: %s", what, moves, strerror(errno));
		cur = spot[at = to];
		if (kind == 2 && moves % 16 == 0) madvise(spot[at], n, 25);
		moves++;
		if (moves % 4) usleep(300);
	}
	stop = 1;
	for (int i = 0; i < WRITERS + 3; i++) pthread_join(t[i], NULL);
	if (h) { kill(h, SIGKILL); waitpid(h, NULL, 0); }
	mprotect(spot[at], n, RW);
	for (int w = 0; w < WRITERS; w++)
		for (int p = 0; p < PAGES; p++)
			CHECK(*slot(spot[at], p, w) == held[w][p], "%s: at the end, writer %d page %d", what, w, p);
	printf("%s: %ld moves, %ld refused for memory, %ld stores, %ld at a gone address, %ld children\n", what, moves, nomem, stores, refused, forks);
	munmap(spot[at], n);
}

int main(int argc, char **argv)
{
	int64_t ms = argc > 2 ? atoi(argv[2]) * 1000 / 3 : 3000;
	if (argc > 3) without = argv[3];
	struct sigaction sa = { .sa_sigaction = on_segv, .sa_flags = SA_NODEFER | SA_SIGINFO };
	sigaction(SIGSEGV, &sa, NULL); sigaction(SIGBUS, &sa, NULL);
	setvbuf(stdout, NULL, _IOLBF, 0);
	size_t each = (PAGES * PG + 3 * MB2) & ~(MB2 - 1);
	char *a = mmap(NULL, ROOMS * each + MB2, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (a == MAP_FAILED) { puts("FAIL mmap"); return 1; }
	a = (char *)(((uintptr_t)a + MB2 - 1) & ~(MB2 - 1));
	/* 0, 0, 5 and 511 pages past a 2 MB boundary; what lies between them stays reserved */
	static const size_t off[ROOMS] = { 0, 0, 5, 511 };
	for (int r = 0; r < ROOMS; r++) spot[r] = a + (size_t)r * each + off[r] * PG;
	int swap = swap_on();
	if (!swap) puts("skip: no swap");
	run("private", 0, ms, swap);
	if (!fails) run("shared", 1, ms, swap);
	if (!fails) run("large pages", 2, ms, swap);
	swap_off(swap);
	if (fails) { printf("FAILED %d\n", fails); return 1; }
	puts("OK");
	return 0;
}
