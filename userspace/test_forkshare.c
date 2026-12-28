// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* fork leaves parent and child with the same leaf page tables until one of them changes
 * something there. Nobody may notice: each sees its own memory, whatever the other does
 * to its half, in whatever order they write, move, protect, swap out and exit. Every page
 * of the region says whose it is and which one it is, in its first and last word.
 *   write    both sides write all pages in a shuffled order, four threads each
 *   chain    five processes, each the child of the one before, end in all orders
 *   half     munmap, mprotect, MADV_DONTNEED, mremap of half a table or a whole one, by the
 *            child and by the parent, the other side looking
 *   shared   a MAP_SHARED page in the same table stays one page
 *   syscall  read(2) into a page writes to the reader's page only
 *   threads  a thread's page never shows what another space wrote
 *   rss      VmRSS follows what is mapped, by the page
 *   swap     the region out to swap, on either side (where /dev/zram0 is)
 *   room     no memory at the first try for a table (test kernels: PR_RANIX_TEST_HOOK)
 * FAIL lines, then OK. */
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
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define PG     4096UL
#define SPAN   (2UL << 20)      /* what one leaf table covers */
#define TABLES 4
#define LEN    (TABLES * SPAN)
#define PAGES  (LEN / PG)
#define WORD   (PG / 8)

static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad = 1; printf("FAIL " __VA_ARGS__); printf("\n"); fflush(stdout); } } while (0)

/* a region of len bytes that starts at a table's first page, the pages around it unmapped */
static uint64_t *region(size_t len)
{
	char *r = mmap(0, len + 2 * SPAN, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (r == MAP_FAILED) { puts("FAIL mmap"); exit(1); }
	char *a = (char *)(((uintptr_t)r + SPAN - 1) & ~(SPAN - 1));
	munmap(r, len + 2 * SPAN);
	a = mmap(a, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	if (a == MAP_FAILED) { puts("FAIL mmap at a table"); exit(1); }
	madvise(a, len, MADV_NOHUGEPAGE);
	return (uint64_t *)a;
}

static uint64_t mark(uint64_t who, size_t i) { return who << 32 | (i + 1); }
static void put(uint64_t *m, size_t i, uint64_t who) { m[i * WORD] = m[i * WORD + WORD - 1] = mark(who, i); }
static int is(volatile uint64_t *m, size_t i, uint64_t who) { return m[i * WORD] == mark(who, i) && m[i * WORD + WORD - 1] == mark(who, i); }
static void fill(uint64_t *m, size_t from, size_t to, uint64_t who) { for (size_t i = from; i < to; i++) put(m, i, who); }

/* how many pages of [from, to) are not who's; i counts from the region's start */
static int wrong(uint64_t *m, size_t from, size_t to, uint64_t who)
{
	int n = 0;
	for (size_t i = from; i < to; i++) n += !is(m, i, who);
	return n;
}

static int ended(pid_t c)
{
	int s = -1;
	while (waitpid(c, &s, 0) < 0 && errno == EINTR) { }
	return WIFEXITED(s) ? WEXITSTATUS(s) : 128 + WTERMSIG(s);
}

typedef struct { int go[2], done[2]; } turn_t;   /* the parent says go, the child says done */
static void turn_make(turn_t *t) { if (pipe(t->go) || pipe(t->done)) { puts("FAIL pipe"); exit(1); } }
static void turn_end(turn_t *t) { close(t->go[0]); close(t->go[1]); close(t->done[0]); close(t->done[1]); }
static void say(int fd) { char c = 1; if (write(fd, &c, 1) != 1) _exit(99); }
static void hear(int fd) { char c; if (read(fd, &c, 1) != 1) _exit(98); }

/* ---- write ---- */
typedef struct { uint64_t *m; uint64_t who; unsigned t, seed; } writer_t;
static void *writer(void *p)
{
	writer_t *w = p;
	unsigned step = 2 * (w->seed % (PAGES / 2)) + 1;   /* odd: every page once */
	for (size_t k = w->t; k < PAGES; k += 4) put(w->m, (k * step + w->seed) % PAGES, w->who);
	return 0;
}
static void write_all(uint64_t *m, uint64_t who, unsigned seed)
{
	pthread_t t[4];
	writer_t w[4];
	for (unsigned i = 0; i < 4; i++) { w[i] = (writer_t){ m, who, i, seed }; pthread_create(&t[i], 0, writer, &w[i]); }
	for (int i = 0; i < 4; i++) pthread_join(t[i], 0);
}
static void both_write(uint64_t *m)
{
	fill(m, 0, PAGES, 1);
	for (unsigned r = 0; r < 30; r++) {
		uint64_t was = r ? 1000 + r - 1 : 1;
		pid_t c = fork();
		if (!c) {
			int before = r & 1 ? wrong(m, 0, PAGES, was) : 0;
			write_all(m, 2000 + r, 7919 * r + 3);
			_exit(before ? 2 : wrong(m, 0, PAGES, 2000 + r) ? 3 : 0);
		}
		write_all(m, 1000 + r, 104729 * r + 11);
		int n = wrong(m, 0, PAGES, 1000 + r), s = ended(c), n2 = wrong(m, 0, PAGES, 1000 + r);
		CHECK(!n && !n2 && !s, "write round %u: %d pages of the parent's wrong, %d after the child, child says %d", r, n, n2, s);
		if (bad) return;
	}
}

/* ---- chain ---- */
#define DEEP 5
typedef struct { int down[DEEP][2], up[2]; } chain_t;
static void chain_link(uint64_t *m, chain_t *ch, int d)
{
	pid_t c = -1;
	if (d + 1 < DEEP && !(c = fork())) chain_link(m, ch, d + 1);
	size_t n = 2 * SPAN / PG;
	for (size_t i = (size_t)d; i < n; i += DEEP) put(m, i, 10 + d);   /* one page in five is its own */
	say(ch->up[1]);
	hear(ch->down[d][0]);
	int e = 0;
	for (size_t i = 0; i < n; i++) {
		int of = (int)(i % DEEP);
		/* an ancestor's page: as before it wrote, or its own store if that came before the fork */
		if (of == d) e += !is(m, i, 10 + d);
		else if (of > d) e += !is(m, i, 1);
		else e += !is(m, i, 1) && !is(m, i, 10 + of);
	}
	say(ch->up[1]);
	_exit(e != 0);
}
static void chain(uint64_t *m)
{
	int ord[DEEP] = { 0, 1, 2, 3, 4 };
	prctl(PR_SET_CHILD_SUBREAPER, 1);
	for (int round = 0; round < 120 && !bad; round++) {
		chain_t ch;
		fill(m, 0, 2 * SPAN / PG, 1);
		for (int i = 0; i < DEEP; i++) if (pipe(ch.down[i])) { puts("FAIL pipe"); exit(1); }
		if (pipe(ch.up)) { puts("FAIL pipe"); exit(1); }
		if (!fork()) chain_link(m, &ch, 0);
		for (int i = 0; i < DEEP; i++) hear(ch.up[0]);
		for (int i = 0; i < DEEP; i++) { say(ch.down[ord[i]][1]); hear(ch.up[0]); }
		int s, e = 0;
		while (wait(&s) > 0) e |= s;
		CHECK(!e, "chain: order %d%d%d%d%d, a process saw another's page (%x)", ord[0], ord[1], ord[2], ord[3], ord[4], e);
		CHECK(!wrong(m, 0, 2 * SPAN / PG, 1), "chain: the first process' pages changed");
		for (int i = 0; i < DEEP; i++) { close(ch.down[i][0]); close(ch.down[i][1]); }
		close(ch.up[0]); close(ch.up[1]);
		int i = DEEP - 2, j = DEEP - 1, t;               /* the next order */
		while (i >= 0 && ord[i] > ord[i + 1]) i--;
		if (i < 0) break;
		while (ord[j] < ord[i]) j--;
		t = ord[i]; ord[i] = ord[j]; ord[j] = t;
		for (int a = i + 1, b = DEEP - 1; a < b; a++, b--) { t = ord[a]; ord[a] = ord[b]; ord[b] = t; }
	}
}

/* ---- half ---- */
static sigjmp_buf out;
static void segv(int s) { (void)s; siglongjmp(out, 1); }
static int faults(volatile uint64_t *w, int store)
{
	struct sigaction a = { .sa_handler = segv }, o;
	int f = 1;
	sigaction(SIGSEGV, &a, &o);
	if (!sigsetjmp(out, 1)) { if (store) *w = 5; else (void)*w; f = 0; }
	sigaction(SIGSEGV, &o, 0);
	return f;
}

enum { UNMAP, RDONLY, NONE, DONTNEED, MOVE, OPS };
static const char *opname[] = { "munmap", "mprotect read", "mprotect none", "MADV_DONTNEED", "mremap" };

/* the operation on pages [a, b), and what the one who does it must see. 0: right */
static int act(uint64_t *m, int op, size_t a, size_t b, uint64_t who)
{
	char *at = (char *)m + a * PG;
	size_t len = (b - a) * PG;
	uint64_t *mid = m + (a + b) / 2 * WORD;
	int e = 0;
	if (op == UNMAP) e = munmap(at, len) || !faults(mid, 0) || !faults((uint64_t *)at, 0);
	if (op == RDONLY) e = mprotect(at, len, PROT_READ) || !faults(mid, 1) || !faults((uint64_t *)at, 1) || wrong(m, a, b, who);
	if (op == NONE) {
		e = mprotect(at, len, PROT_NONE) || !faults(mid, 0) || !faults((uint64_t *)at, 1);
		e |= mprotect(at, len, PROT_READ | PROT_WRITE) || wrong(m, a, b, who);
	}
	if (op == DONTNEED) {
		e = madvise(at, len, MADV_DONTNEED);
		for (size_t i = a; i < b && !e; i++) e = m[i * WORD] || m[i * WORD + WORD - 1];
	}
	if (op == MOVE) {
		uint64_t *to = mremap(at, len, len, MREMAP_MAYMOVE | MREMAP_FIXED, (char *)region(LEN) + (a % 3) * PG);
		e = to == MAP_FAILED || !faults(mid, 0);
		for (size_t i = a; i < b && !e; i++) e = to[(i - a) * WORD] != mark(who, i) || to[(i - a) * WORD + WORD - 1] != mark(who, i);
		if (!e) for (size_t i = a; i < b; i++) to[(i - a) * WORD] = 9;   /* its own: the other side must not see it */
	}
	e |= wrong(m, 0, a, who) || wrong(m, b, PAGES, who);
	fill(m, 0, a, who + 1);
	fill(m, b, PAGES, who + 1);
	return e | (wrong(m, 0, a, who + 1) || wrong(m, b, PAGES, who + 1));
}

static void half(void)
{
	const size_t T = SPAN / PG;
	const size_t range[][2] = { { 0, T / 2 }, { T / 2, T }, { T / 4, T + T / 4 }, { T, 2 * T }, { 1, 3 * T - 1 }, { 7, 8 }, { 0, PAGES } };
	for (int op = 0; op < OPS; op++)
		for (unsigned r = 0; r < sizeof range / sizeof *range; r++)
			for (int parent = 0; parent < 2; parent++) {
				uint64_t *m = region(LEN);
				size_t a = range[r][0], b = range[r][1];
				turn_t t;
				turn_make(&t);
				fill(m, 0, PAGES, 1);
				pid_t c = fork();
				if (!c) {
					int e;
					if (!parent) { e = act(m, op, a, b, 1); say(t.done[1]); hear(t.go[0]); }
					else { hear(t.go[0]); e = wrong(m, 0, PAGES, 1); fill(m, 0, PAGES, 4); e |= wrong(m, 0, PAGES, 4); }
					_exit(e != 0);
				}
				int e;
				if (parent) { e = act(m, op, a, b, 1); say(t.go[1]); }
				else { hear(t.done[0]); e = wrong(m, 0, PAGES, 1); fill(m, 0, PAGES, 4); e |= wrong(m, 0, PAGES, 4); say(t.go[1]); }
				int s = ended(c);
				CHECK(!e && !s, "%s of pages %zu to %zu by the %s: parent %d, child %d", opname[op], a, b, parent ? "parent" : "child", e, s);
				turn_end(&t);
				munmap(m, LEN);
			}
}

/* ---- shared, syscall ---- */
static void shared_and_read(void)
{
	uint64_t *m = region(LEN), *s = m + 10 * WORD;
	if (mmap(s, PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) { puts("FAIL mmap shared"); exit(1); }
	fill(m, 0, PAGES, 1);
	turn_t t;
	turn_make(&t);
	pid_t c = fork();
	if (!c) {
		hear(t.go[0]);
		int e = s[0] != 77;             /* through the table both have */
		put(m, 11, 5);                  /* now it has its own */
		s[1] = 78;
		say(t.done[1]);
		hear(t.go[0]);
		e |= s[2] != 79;
		int z = open("/dev/zero", O_RDONLY);
		e |= read(z, m + 20 * WORD, PG) != (ssize_t)PG || m[20 * WORD] || !is(m, 21, 1);
		e |= read(z, m + (SPAN / PG + 20) * WORD, PG) != (ssize_t)PG || m[(SPAN / PG + 20) * WORD];   /* a table still shared */
		_exit(e);
	}
	s[0] = 77;
	say(t.go[1]);
	hear(t.done[0]);
	CHECK(s[1] == 78, "shared: the child's store to a shared page is not there");
	s[2] = 79;
	say(t.go[1]);
	int st = ended(c);
	CHECK(!st, "shared, syscall: the child says %d", st);
	CHECK(is(m, 11, 1) && is(m, 20, 1) && is(m, SPAN / PG + 20, 1), "syscall: the child's stores are in the parent");
	turn_end(&t);
	munmap(m, LEN);
}

/* ---- threads ---- */
static volatile int stop, seen;
static uint64_t *tm_;
static void *counts(void *p)
{
	size_t i = (size_t)p;
	uint64_t n = tm_[i * WORD] & 0xffffffff;
	while (!stop) {
		for (size_t k = i; k < PAGES; k += 512) {      /* a page in each table */
			volatile uint64_t *w = tm_ + k * WORD;
			if (*w != n) { seen = 1; return 0; }
		}
		n++;
		for (size_t k = i; k < PAGES; k += 512) tm_[k * WORD] = n;
	}
	return 0;
}
static void threads(void)
{
	uint64_t *m = tm_ = region(LEN);
	pthread_t t[3];
	for (size_t i = 0; i < PAGES; i++) m[i * WORD] = 1;
	stop = seen = 0;
	for (size_t i = 0; i < 3; i++) pthread_create(&t[i], 0, counts, (void *)(i * 100));
	for (int r = 0; r < 300 && !seen; r++) {
		pid_t c = fork();
		if (!c) {
			for (size_t i = 0; i < PAGES; i += r & 1 ? 1 : 100) m[i * WORD] = ~0ULL - i;
			for (size_t i = 0; i < PAGES; i += r & 1 ? 1 : 100) if (m[i * WORD] != ~0ULL - i) _exit(1);
			_exit(0);
		}
		if (r & 2) m[(size_t)(r % 512) * WORD + 5] = (uint64_t)r;
		int s = ended(c);
		CHECK(!s, "threads: child %d says %d", r, s);
		if (s) break;
	}
	stop = 1;
	for (int i = 0; i < 3; i++) pthread_join(t[i], 0);
	CHECK(!seen, "threads: a thread's page held another value than it stored");
	munmap(m, LEN);
}

/* ---- rss ---- */
static long rss_kb(void)
{
	char b[4096];
	int f = open("/proc/self/status", O_RDONLY);
	ssize_t n = read(f, b, sizeof b - 1);
	close(f);
	if (n <= 0) return -1;
	b[n] = 0;
	char *at = strstr(b, "VmRSS:");
	return at ? atol(at + 6) : -1;
}
#define NEAR(a, b) (labs((a) - (b)) <= 1024)   /* libc's own pages, and Linux counts in batches per CPU */
static void rss(void)
{
	uint64_t *m = region(LEN);
	fill(m, 0, PAGES, 1);
	long full = rss_kb(), mb = 1024;
	for (int r = 0; r < 20 && !bad; r++) {
		turn_t t;
		turn_make(&t);
		pid_t c = fork();
		if (!c) {
			long a = rss_kb();
			munmap(m, SPAN);                                    /* a whole table */
			long b = rss_kb();
			munmap((char *)m + SPAN, SPAN / 2);                 /* half of one */
			long d = rss_kb();
			m[3 * SPAN / 8] = 1;                                /* one page of the last: no change */
			long e = rss_kb();
			say(t.done[1]);
			hear(t.go[0]);
			int ok = a <= full + mb && a >= 8 * mb && NEAR(a - b, 2 * mb) && NEAR(b - d, mb) && NEAR(d, e);
			if (!ok) printf("child's VmRSS: %ld, %ld with a table less, %ld with half of one, %ld kB\n", a, b, d, e);
			fflush(stdout);
			_exit(!ok);
		}
		hear(t.done[0]);
		long with = rss_kb();
		if (r & 1) fill(m, 0, PAGES, 2);
		say(t.go[1]);
		int s = ended(c);
		long after = rss_kb();
		CHECK(!s && NEAR(with, full) && NEAR(after, full), "rss: round %d, %ld kB, %ld beside the child, %ld after it, child %d", r, full, with, after, s);
		turn_end(&t);
	}
	munmap(m, LEN);
	long gone = rss_kb();
	CHECK(NEAR(full - gone, 8 * mb), "rss: %ld kB with the region, %ld without", full, gone);
}

/* ---- swap ---- */
static int put_file(const char *p, const char *s)
{
	int f = open(p, O_WRONLY);
	if (f < 0) return -1;
	ssize_t n = write(f, s, strlen(s));
	close(f);
	return n == (ssize_t)strlen(s) ? 0 : -1;
}
static int swap_begin(void)
{
	static char hdr[4096];
	uint32_t *w = (uint32_t *)(hdr + 1024);
	put_file("/sys/block/zram0/reset", "1");
	if (put_file("/sys/block/zram0/disksize", "67108864")) return -1;
	int f = open("/dev/zram0", O_RDWR);
	if (f < 0) return -1;
	w[0] = 1;
	w[1] = 67108864 / 4096 - 1;
	memcpy(hdr + 4096 - 10, "SWAPSPACE2", 10);
	int r = write(f, hdr, 4096) == 4096 ? 0 : -1;
	close(f);
	return r ? r : (int)syscall(SYS_swapon, "/dev/zram0", 0);
}
static void swapped(void)
{
	if (swap_begin()) { puts("skip swap: no /dev/zram0"); return; }
	for (int r = 0; r < 8 && !bad; r++) {
		uint64_t *m = region(LEN);
		fill(m, 0, PAGES, 1);
		if (r & 1) madvise(m, LEN / 2 + SPAN / 2, MADV_PAGEOUT);      /* slots in the tables that are lent */
		pid_t c = fork();
		if (!c) {
			if (r & 2) madvise(m, LEN, MADV_PAGEOUT);
			int e = r & 4 ? wrong(m, 0, PAGES, 1) : 0;
			fill(m, 0, PAGES / 2, 2);
			madvise(m, LEN, MADV_PAGEOUT);
			munmap((char *)m + LEN - SPAN - SPAN / 2, SPAN / 2);
			_exit(e || wrong(m, 0, PAGES / 2, 2) || wrong(m, PAGES / 2, PAGES - 768, 1) || wrong(m, PAGES - 512, PAGES, 1));
		}
		madvise(m, LEN, MADV_PAGEOUT);
		int n = wrong(m, 0, PAGES, 1), s = ended(c);
		madvise(m, LEN, MADV_PAGEOUT);
		n += wrong(m, 0, PAGES, 1);
		fill(m, 0, PAGES, 3);
		CHECK(!n && !s && !wrong(m, 0, PAGES, 3), "swap round %d: %d pages wrong, child %d", r, n, s);
		munmap(m, LEN);
	}
	CHECK(syscall(SYS_swapoff, "/dev/zram0") == 0, "swapoff: %s", strerror(errno));
	put_file("/sys/block/zram0/reset", "1");
}

int main(void)
{
	setvbuf(stdout, 0, _IOLBF, 0);
	uint64_t *m = region(LEN);
	both_write(m);
	puts("write done");
	chain(m);
	munmap(m, LEN);
	puts("chain done");
	half();
	puts("half done");
	shared_and_read();
	threads();
	puts("threads done");
	rss();
	swapped();
	puts("swap done");
	if (prctl(0x52580020, 128, 0, 0, 0) == 0) { half(); prctl(0x52580020, 0, 0, 0, 0); puts("room done"); }
	else puts("skip room: not a test kernel");
	puts(bad ? "FAIL" : "OK");
	return bad;
}
