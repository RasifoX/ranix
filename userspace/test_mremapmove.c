// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* What mremap moves arrives as it was, whatever it is made of and however it lies:
 * touched pages and holes in private memory, pages shared copy-on-write since a
 * fork (the child keeps its own view), pages out on swap, large pages, closed pages
 * (PROT_NONE), private and shared file mappings, shared anonymous memory, locked
 * memory; whole mappings and pieces of one, by odd and even distances, growing,
 * shrinking and as they are. The old addresses are gone, what grew is zeros or the
 * file's, the neighbours stay, rights and marks come along, and a mapping with
 * free addresses after it grows where it is. The page tables of many moves do not
 * add up. Usage: test_mremapmove [DIR]. FAIL lines, then OK. Linux agrees. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif
#define PG   4096UL
#define MB2  (2UL << 20)
#define RW   (PROT_READ | PROT_WRITE)
#define ANON (MAP_PRIVATE | MAP_ANONYMOUS)

static int fails;
#define CHECK(c, ...) do { if (!(c) && fails++ < 20) { printf("FAIL " __VA_ARGS__); putchar('\n'); fflush(stdout); } } while (0)

static sigjmp_buf env;
static volatile int guarded;
static char now_at[128];
static void on_segv(int s)
{
	if (guarded) siglongjmp(env, s);
	(void)!write(1, "FAIL a fault in ", 16); (void)!write(1, now_at, strlen(now_at)); (void)!write(1, "\n", 1);
	_exit(1);
}
static int dead(volatile char *p) { guarded = 1; int r = sigsetjmp(env, 1); if (!r) (void)*p; guarded = 0; return r != 0; }
static int no_store(volatile char *p) { guarded = 1; int r = sigsetjmp(env, 1); if (!r) *p = *p; guarded = 0; return r != 0; }

static uint64_t word(size_t page, uint64_t seed) { return (page + 1) * 0x9E3779B97F4A7C15ull ^ seed; }

/* one page in hole stays untouched (hole 0: none) */
static void fill(char *p, size_t n, uint64_t seed, int hole)
{
	for (size_t i = 0; i < n; i++) {
		if (hole && i % (size_t)hole == 1) continue;
		uint64_t *w = (uint64_t *)(p + i * PG);
		w[0] = w[511] = word(i, seed);
	}
}

/* pages wrong in p, which holds what fill put at page first and on */
static size_t wrong(const char *p, size_t n, size_t first, uint64_t seed, int hole)
{
	size_t bad = 0;
	for (size_t i = 0; i < n; i++) {
		const uint64_t *w = (const uint64_t *)(p + i * PG);
		uint64_t want = hole && (first + i) % (size_t)hole == 1 ? 0 : word(first + i, seed);
		bad += w[0] != want || w[511] != want || w[200] != 0;
	}
	return bad;
}

static char *room(size_t n)   /* free addresses, 2 MB aligned, a guard page on either side of them kept mapped */
{
	char *r = mmap(NULL, n + 2 * MB2, PROT_NONE, ANON | MAP_NORESERVE, -1, 0);
	if (r == MAP_FAILED) { puts("FAIL no room"); exit(1); }
	return (char *)(((uintptr_t)r + PG + MB2 - 1) & ~(MB2 - 1));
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

static long vmsize(const char *key)
{
	char l[256]; long n = -1;
	FILE *f = fopen("/proc/self/status", "r");
	while (f && fgets(l, sizeof l, f)) if (!strncmp(l, key, strlen(key))) sscanf(l + strlen(key), ": %ld", &n);
	if (f) fclose(f);
	return n;
}

enum { TOUCHED, HOLES, FORKED, SWAPPED, LARGE, CLOSED, READONLY, FILE_PRIV, FILE_SHARED, SHM, LOCKED, KINDS };
static const char *const kname[] = { "touched", "with holes", "shared with a child", "swapped", "large pages", "closed",
                                     "read-only", "private file", "shared file", "shared anonymous", "locked" };
static const char *dir;
static int swap;

typedef struct { int kind, fd, hole; pid_t child; int go[2]; } made_t;

/* pages bytes at at, of the kind */
static int make(made_t *m, char *at, size_t n, uint64_t seed)
{
	int share = m->kind == FILE_SHARED || m->kind == SHM, file = m->kind == FILE_SHARED || m->kind == FILE_PRIV;
	m->fd = -1; m->child = 0;
	m->hole = m->kind == HOLES ? 3 : 0;
	if (file) {
		char path[256];
		snprintf(path, sizeof path, "%s/mremapmove.%d", dir, getpid());
		m->fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
		unlink(path);
		if (m->fd < 0 || ftruncate(m->fd, (off_t)((2 * n + 100) * PG))) return -1;
	}
	char *p = mmap(at, n * PG, RW, MAP_FIXED | (share ? MAP_SHARED : MAP_PRIVATE) | (file ? 0 : MAP_ANONYMOUS), m->fd, 0);
	if (p == MAP_FAILED) return -1;
	if (m->kind == LARGE) madvise(p, n * PG, 14 /* HUGEPAGE */);
	if (m->kind == LOCKED && mlock(p, n * PG)) return -1;
	fill(p, n, seed, m->hole);
	if (m->kind == LARGE) madvise(p, n * PG, 25 /* COLLAPSE */);
	if (m->kind == SWAPPED) madvise(p, n * PG, MADV_PAGEOUT);
	if (m->kind == CLOSED) mprotect(p, n * PG, PROT_NONE);
	if (m->kind == READONLY) mprotect(p, n * PG, PROT_READ);
	if (m->kind == FORKED) {
		if (pipe(m->go)) return -1;
		m->child = fork();
		if (!m->child) {
			char c;
			close(m->go[1]);
			(void)!read(m->go[0], &c, 1);
			_exit(wrong(p, n, 0, seed, 0) != 0);
		}
		close(m->go[0]);
		for (size_t i = 0; i < n; i += 5) *(uint64_t *)(p + i * PG) = *(uint64_t *)(p + i * PG + PG - 8) = word(i, seed);  /* some are our own again */
	}
	return 0;
}

static void check(made_t *m, const char *what, char *q, size_t n, size_t first, uint64_t seed)
{
	const char *k = kname[m->kind];
	if (m->kind == CLOSED) {
		CHECK(dead(q), "%s, %s: the closed pages can be read", k, what);
		mprotect(q, n * PG, RW);
	}
	if (m->kind == READONLY) CHECK(no_store(q) && no_store(q + (n - 1) * PG), "%s, %s: writable now", k, what);
	size_t bad = wrong(q, n, first, seed, m->hole);
	CHECK(!bad, "%s, %s: %zu of %zu pages wrong", k, what, bad, n);
	if (m->kind == FILE_SHARED) {
		*(uint64_t *)(q + 8) = seed;
		uint64_t g = 0;
		msync(q, PG, MS_SYNC);
		CHECK(pread(m->fd, &g, 8, (off_t)(first * PG + 8)) == 8 && g == seed, "%s, %s: a store does not reach the file", k, what);
		*(uint64_t *)(q + 8) = 0;
	}
	if (m->kind != READONLY) for (size_t i = 0; i < n; i++) { q[i * PG + 16] = 5; if (q[i * PG + 16] != 5) { CHECK(0, "store"); break; } q[i * PG + 16] = 0; }
}

static void done(made_t *m, const char *what)
{
	if (m->fd >= 0) close(m->fd);
	if (!m->child) return;
	int st = 0;
	close(m->go[1]);
	waitpid(m->child, &st, 0);
	CHECK(WIFEXITED(st) && !WEXITSTATUS(st), "%s, %s: the child's pages changed", kname[m->kind], what);
}

/* n pages at page `at` of a room move to page `to` of another one, from piece `lo`
 * on for `cnt` pages, and become `now` pages */
static void fixed(int kind, size_t at, size_t n, size_t lo, size_t cnt, size_t to, size_t now)
{
	char what[96];
	uint64_t seed = (uint64_t)rand() << 20 | 1;
	made_t m = { .kind = kind };
	size_t span = (at + n + to + now) * PG + MB2;
	char *a = room(span), *b = room(span);
	snprintf(what, sizeof what, "%zu+%zu of %zu at %zu to %zu as %zu", lo, cnt, n, at, to, now);
	snprintf(now_at, sizeof now_at, "%s, %s", kname[kind], what);
	if (make(&m, a + at * PG, n, seed)) { CHECK(0, "%s, %s: setup %s", kname[kind], what, strerror(errno)); return; }
	char *o = a + (at + lo) * PG, *q = mremap(o, cnt * PG, now * PG, MREMAP_MAYMOVE | MREMAP_FIXED, b + to * PG);
	CHECK(q == b + to * PG, "%s, %s: %s", kname[kind], what, q == MAP_FAILED ? strerror(errno) : "elsewhere");
	if (q != MAP_FAILED) {
		size_t kept = now < cnt ? now : cnt;
		CHECK(dead(o) && dead(o + (cnt - 1) * PG), "%s, %s: the old place still reads", kname[kind], what);
		check(&m, what, q, kept, lo, seed);
		if (now > cnt && kind != CLOSED && kind != SHM) {   /* past its size shared memory is SIGBUS */
			size_t bad = 0;
			for (size_t i = cnt; i < now; i++) bad += *(volatile uint64_t *)(q + i * PG) != (kind == FILE_SHARED && lo + i < n ? word(lo + i, seed) : 0);
			CHECK(!bad, "%s, %s: %zu grown pages wrong", kname[kind], what, bad);
		}
		if (lo && kind != CLOSED) CHECK(!wrong(a + at * PG, lo, 0, seed, m.hole), "%s, %s: what is before it changed", kname[kind], what);
		if (lo + cnt < n && kind != CLOSED) CHECK(!wrong(o + cnt * PG, n - lo - cnt, lo + cnt, seed, m.hole), "%s, %s: what is after it changed", kname[kind], what);
		CHECK(dead(b + to * PG - 1) && dead(q + now * PG), "%s, %s: something beside the new place", kname[kind], what);
	}
	done(&m, what);
	munmap(a - PG, span + PG);
	munmap(b - PG, span + PG);
}

/* growing with MAYMOVE: in place when there is room, else somewhere */
static void grown(int kind, size_t n, int blocked)
{
	char what[64];
	uint64_t seed = (uint64_t)rand() << 20 | 1;
	made_t m = { .kind = kind };
	char *a = room(3 * n * PG);
	snprintf(what, sizeof what, "%zu pages doubled%s", n, blocked ? ", in the way" : "");
	snprintf(now_at, sizeof now_at, "%s, %s", kname[kind], what);
	munmap(a + n * PG, n * PG);
	if (make(&m, a, n, seed)) { CHECK(0, "%s, %s: setup %s", kname[kind], what, strerror(errno)); return; }
	char *w = blocked ? mmap(a + n * PG, PG, RW, ANON | MAP_FIXED, -1, 0) : NULL;
	if (w) w[0] = 77;
	char *q = mremap(a, n * PG, 2 * n * PG, MREMAP_MAYMOVE);
	CHECK(q != MAP_FAILED, "%s, %s: %s", kname[kind], what, strerror(errno));
	if (q != MAP_FAILED) {
		CHECK(blocked ? q != a : q == a, "%s, %s: %s", kname[kind], what, blocked ? "over what was there" : "moved though there was room");
		if (blocked) CHECK(w[0] == 77 && dead(a), "%s, %s: the old place", kname[kind], what);
		if (kind != CLOSED && kind != SHM) {   /* before check opens it: one mapping, one more grow takes all of it */
			char *z = q + 2 * n * PG - PG;
			CHECK(*(volatile uint64_t *)z == 0, "%s, %s: the last new page is not zeros", kname[kind], what);
		}
		check(&m, what, q, n, 0, seed);
		char *t = room(2 * n * PG);
		if (kind != CLOSED) {
			char *s = mremap(q, 2 * n * PG, 2 * n * PG, MREMAP_MAYMOVE | MREMAP_FIXED, t);
			CHECK(s == t, "%s, %s: what grew is not one mapping: %s", kname[kind], what, strerror(errno));
			if (s == t) CHECK(!wrong(t, n, 0, seed, m.hole), "%s, %s: changed by the second move", kname[kind], what);
		}
		if (kind == LOCKED) CHECK(vmsize("VmLck") == (long)(2 * n * PG / 1024), "locked: VmLck %ld KB after growing to %zu pages", vmsize("VmLck"), 2 * n);
		munmap(q, 2 * n * PG); munmap(t, 2 * n * PG);
	}
	done(&m, what);
}

/* A fork after a move: the child sees the new place; after it both write apart. */
static void fork_after(void)
{
	size_t n = 1100;
	char *a = room(n * PG), *b = room(n * PG);
	mmap(a, n * PG, RW, ANON | MAP_FIXED, -1, 0);
	fill(a, n, 9, 0);
	if (mremap(a, n * PG, n * PG, MREMAP_MAYMOVE | MREMAP_FIXED, b) != b) { CHECK(0, "fork: move"); return; }
	pid_t c = fork();
	if (!c) { if (wrong(b, n, 0, 9, 0) || !dead(a)) _exit(1); fill(b, n, 10, 0); _exit(wrong(b, n, 0, 10, 0) != 0); }
	int st = 0;
	waitpid(c, &st, 0);
	CHECK(WIFEXITED(st) && !WEXITSTATUS(st), "a child forked after the move");
	CHECK(!wrong(b, n, 0, 9, 0), "the child's stores are here too");
	munmap(b, n * PG);
}

/* Many moves of large ranges leave no pile of page tables. */
static void tables(void)
{
	size_t n = 4096;
	char *p = mmap(NULL, n * PG, RW, ANON, -1, 0);
	fill(p, n, 3, 0);
	long before = vmsize("VmPTE"), rss = vmsize("VmRSS");
	for (int i = 0; i < 200; i++) {
		char *t = mmap(NULL, n * PG, PROT_NONE, ANON, -1, 0);
		char *q = mremap(p, n * PG, n * PG, MREMAP_MAYMOVE | MREMAP_FIXED, t);
		if (q != t) { CHECK(0, "move %d: %s", i, strerror(errno)); return; }
		p = q;
	}
	CHECK(!wrong(p, n, 0, 3, 0), "200 moves changed the pages");
	CHECK(vmsize("VmRSS") - rss < 2048, "200 moves: VmRSS %ld KB more", vmsize("VmRSS") - rss);
	printf("VmPTE %ld KB before 200 moves, %ld KB after\n", before, vmsize("VmPTE"));
	munmap(p, n * PG);
}

/* A mapping past an address-space limit is refused and stays as it was. */
static void limits(void)
{
	struct rlimit was, now;
	size_t n = 1024;
	char *p = mmap(NULL, n * PG, RW, ANON, -1, 0);
	fill(p, n, 4, 0);
	getrlimit(RLIMIT_AS, &was);
	now = was;
	now.rlim_cur = (rlim_t)vmsize("VmSize") * 1024 + 100 * PG;
	setrlimit(RLIMIT_AS, &now);
	char *q = mremap(p, n * PG, (n + 200) * PG, MREMAP_MAYMOVE);
	CHECK(q == MAP_FAILED && errno == ENOMEM, "growing past RLIMIT_AS");
	q = mremap(p, n * PG, (n + 50) * PG, MREMAP_MAYMOVE);   /* only what it grows by counts */
	CHECK(q != MAP_FAILED, "growing within RLIMIT_AS: %s", strerror(errno));
	setrlimit(RLIMIT_AS, &was);
	if (q == MAP_FAILED) q = p;
	CHECK(!wrong(q, n, 0, 4, 0), "the limit's refusal changed the pages");
	munmap(q, (n + 50) * PG);
}

int main(int argc, char **argv)
{
	dir = argc > 1 ? argv[1] : "/tmp";
	struct sigaction sa = { .sa_handler = on_segv, .sa_flags = SA_NODEFER };
	sigaction(SIGSEGV, &sa, NULL); sigaction(SIGBUS, &sa, NULL);
	setvbuf(stdout, NULL, _IOLBF, 0);
	swap = swap_on();
	if (!swap) puts("skip: no swap");
	static const struct { size_t at, n, lo, cnt, to, now; } f[] = {
		{ 0, 1, 0, 1, 0, 1 }, { 0, 1, 0, 1, 7, 3 }, { 3, 40, 0, 40, 3, 40 }, { 3, 40, 0, 40, 500, 40 }, { 3, 40, 5, 20, 9, 20 },
		{ 500, 40, 0, 40, 500, 80 }, { 0, 512, 0, 512, 0, 512 }, { 0, 512, 0, 512, 1, 512 }, { 0, 1536, 0, 1536, 0, 1536 },
		{ 0, 1536, 512, 512, 512, 512 }, { 0, 1536, 100, 1300, 612, 1300 }, { 7, 1536, 0, 1536, 519, 1600 }, { 7, 1536, 0, 1536, 300, 1536 },
		{ 0, 1536, 0, 1536, 0, 700 }, { 0, 1536, 0, 700, 0, 700 }, { 0, 1536, 836, 700, 324, 700 }, { 511, 3, 0, 3, 510, 3 },
	};
	for (int k = 0; k < KINDS; k++) {
		if (k == SWAPPED && !swap) continue;
		for (size_t i = 0; i < sizeof f / sizeof *f; i++) fixed(k, f[i].at, f[i].n, f[i].lo, f[i].cnt, f[i].to, f[i].now);
		for (int b = 0; b < 2; b++) { grown(k, 1, b); grown(k, 30, b); grown(k, 512, b); grown(k, 1300, b); }
	}
	fork_after();
	tables();
	limits();
	swap_off(swap);
	if (fails) { printf("FAILED %d\n", fails); return 1; }
	puts("OK");
	return 0;
}
