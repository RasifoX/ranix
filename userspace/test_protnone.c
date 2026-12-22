/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* mprotect(PROT_NONE) puts pages out of reach and keeps what they hold: opened
 * again they read as before, whatever they are (private and shared anonymous
 * memory, a file's private and shared mapping, the heap, the stack, a 2 MB page
 * and, where the machine keeps some, a 1 GB page).
 *   closed   a load and a store are SIGSEGV (SEGV_ACCERR), a system call EFAULT;
 *            /proc/<pid>/mem and ptrace read and write the page all the same,
 *            process_vm_readv does not; mincore says it is in memory
 *   fork     a page shared copy-on-write is each side's own after it was closed
 *            and opened, before the fork or after it
 *   move     mremap takes what a closed page holds along
 *   drop     MADV_DONTNEED drops it, as an open one
 *   race     a thread that reads while another closes and opens the page gets
 *            the value or EFAULT, never anything else
 * Prints FAIL lines, then OK or FAIL. */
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
#include <sys/ptrace.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PG 4096ul
#define NPG 4
#define RW (PROT_READ | PROT_WRITE)
#define MB2 (2ul << 20)
#ifndef MADV_COLLAPSE
#define MADV_COLLAPSE 25
#endif
#ifndef MAP_HUGE_1GB
#define MAP_HUGE_1GB (30 << 26)
#endif

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf(" (line %d)\n", __LINE__); fflush(stdout); fails++; } } while (0)

static uint32_t val(size_t page) { return 0x70000000u + (uint32_t)page * 3 + 1; }
static uint32_t *word(void *p, size_t page) { return (uint32_t *)((char *)p + page * PG + 20); }
static void fill(void *p, size_t n) { for (size_t i = 0; i < n; i++) *word(p, i) = val(i); }
static size_t lost(void *p, size_t n)
{
	size_t bad = 0;
	for (size_t i = 0; i < n; i++) bad += *word(p, i) != val(i);
	return bad;
}

/* what a system call reads there: 1 and the value, or 0 for EFAULT */
static int peek(const uint32_t *w, uint32_t *got)
{
	int fd[2], r = 0;
	if (pipe(fd)) return -1;
	ssize_t n = write(fd[1], w, sizeof(*w));
	if (n == sizeof(*w)) r = read(fd[0], got, sizeof(*got)) == sizeof(*got) ? 1 : -1;
	else if (errno != EFAULT) r = -1;
	close(fd[0]); close(fd[1]);
	return r;
}

/* can a system call write there: 1, or 0 for EFAULT */
static int poke(uint32_t *w)
{
	int fd[2];
	uint32_t v = 7;
	if (pipe(fd) || write(fd[1], &v, sizeof(v)) != sizeof(v)) return -1;
	ssize_t n = read(fd[0], w, sizeof(*w));
	int r = n == sizeof(*w) ? 1 : errno == EFAULT ? 0 : -1;
	close(fd[0]); close(fd[1]);
	return r;
}

static sigjmp_buf jb;
static volatile int code;
static void on_segv(int s, siginfo_t *si, void *u) { (void)s; (void)u; code = si->si_code; siglongjmp(jb, 1); }

/* the si_code of the SIGSEGV an access gets, 0 for none */
static int touch(volatile uint32_t *w, int store)
{
	struct sigaction sa = { .sa_sigaction = on_segv, .sa_flags = SA_SIGINFO }, old;
	sigaction(SIGSEGV, &sa, &old);
	code = 0;
	if (!sigsetjmp(jb, 1)) { if (store) *w = 9; else (void)*w; }
	sigaction(SIGSEGV, &old, NULL);
	return code;
}

/* n pages of any kind, full of their values: closed, then open again */
static void t_keep(const char *what, void *p, size_t n)
{
	uint32_t v;
	if (p == MAP_FAILED || !p) { CHECK(0, "%s: no memory: %s", what, strerror(errno)); return; }
	fill(p, n);
	CHECK(mprotect(p, n * PG, PROT_NONE) == 0, "%s: mprotect NONE: %s", what, strerror(errno));
	CHECK(touch(word(p, 0), 0) == SEGV_ACCERR, "%s: a load gave %d, not SEGV_ACCERR", what, code);
	CHECK(touch(word(p, n - 1), 1) == SEGV_ACCERR, "%s: a store gave %d, not SEGV_ACCERR", what, code);
	CHECK(peek(word(p, n / 2), &v) == 0, "%s: a system call reads it", what);
	CHECK(poke(word(p, 0)) == 0, "%s: a system call writes it", what);
	CHECK(mprotect(p, n * PG, PROT_READ) == 0, "%s: mprotect READ: %s", what, strerror(errno));
	CHECK(lost(p, n) == 0, "%s: %zu of %zu pages lost", what, lost(p, n), n);
	CHECK(touch(word(p, 0), 1) == SEGV_ACCERR, "%s: a store to the read-only page gave %d", what, code);
	mprotect(p, n * PG, PROT_NONE);
	CHECK(mprotect(p, n * PG, RW) == 0, "%s: mprotect RW: %s", what, strerror(errno));
	CHECK(lost(p, n) == 0, "%s: %zu of %zu pages lost the second time", what, lost(p, n), n);
	*word(p, 0) = 5;
	CHECK(*word(p, 0) == 5, "%s: cannot be written again", what);
}

static void t_kinds(void)
{
	char name[] = "/tmp/protnoneXXXXXX", b[NPG * PG];
	int fd = mkstemp(name);
	unlink(name);
	memset(b, 0x11, sizeof(b));
	if (fd < 0 || write(fd, b, sizeof(b)) != (ssize_t)sizeof(b)) { CHECK(0, "a file: %s", strerror(errno)); return; }

	t_keep("private anonymous", mmap(NULL, NPG * PG, RW, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), NPG);
	t_keep("shared anonymous", mmap(NULL, NPG * PG, RW, MAP_SHARED | MAP_ANONYMOUS, -1, 0), NPG);
	t_keep("private file", mmap(NULL, NPG * PG, RW, MAP_PRIVATE, fd, 0), NPG);
	CHECK(pread(fd, b, sizeof(b), 0) == (ssize_t)sizeof(b) && *word(b, 1) == 0x11111111, "a private store reached the file");
	uint32_t *s = mmap(NULL, NPG * PG, RW, MAP_SHARED, fd, 0);
	t_keep("shared file", s, NPG);
	uint32_t v = 0;
	mprotect(s, NPG * PG, PROT_NONE);   /* the store t_keep left, from a closed page to the file */
	CHECK(msync(s, NPG * PG, MS_SYNC) == 0 && pread(fd, &v, 4, 20) == 4 && v == 5, "a store did not reach the file: %x", v);
	close(fd);

	char *h = sbrk(0);
	h = sbrk((intptr_t)((PG - (uintptr_t)h % PG) % PG + NPG * PG)) == (void *)-1 ? NULL : (char *)(((uintptr_t)h + PG - 1) & ~(PG - 1));
	t_keep("heap", h, NPG);
	char st[(NPG + 1) * PG];
	t_keep("stack", (void *)(((uintptr_t)st + PG - 1) & ~(PG - 1)), NPG);
}

/* who may still read and write a closed page */
static void t_others(void)
{
	uint32_t *p = mmap(NULL, NPG * PG, RW, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), v = 0;
	fill(p, 2);   /* the other two never touched */
	mprotect(p, NPG * PG, PROT_NONE);
	unsigned char in[NPG] = {0};
	CHECK(mincore(p, NPG * PG, in) == 0 && (in[0] & 1) && (in[1] & 1) && !(in[2] & 1), "mincore: %d %d %d", in[0], in[1], in[2]);

	int fd = open("/proc/self/mem", O_RDWR);
	CHECK(pread(fd, &v, 4, (off_t)(uintptr_t)word(p, 1)) == 4 && v == val(1), "/proc/self/mem reads %x: %s", v, strerror(errno));
	v = 0x1234;
	CHECK(pwrite(fd, &v, 4, (off_t)(uintptr_t)word(p, 1)) == 4, "/proc/self/mem write: %s", strerror(errno));
	close(fd);
	CHECK(peek(word(p, 1), &v) == 0, "open after /proc/self/mem");

	struct iovec l = { &v, 4 }, r = { word(p, 0), 4 };
	errno = 0;
	CHECK(process_vm_readv(getpid(), &l, 1, &r, 1, 0) == -1 && errno == EFAULT, "process_vm_readv of a closed page: %s", strerror(errno));
	mprotect(p, PG, PROT_READ);
	CHECK(process_vm_readv(getpid(), &l, 1, &r, 1, 0) == 4 && v == val(0), "process_vm_readv of an open page: %s", strerror(errno));
	errno = 0;
	CHECK(process_vm_writev(getpid(), &l, 1, &r, 1, 0) == -1 && errno == EFAULT, "process_vm_writev to a read-only page: %s", strerror(errno));
	CHECK(mprotect(p, NPG * PG, RW) == 0 && *word(p, 1) == 0x1234 && *word(p, 0) == val(0) && *word(p, 2) == 0, "after /proc/self/mem: %x", *word(p, 1));

	fill(p, NPG);
	mprotect(p, NPG * PG, PROT_NONE);
	pid_t c = fork();
	if (c == 0) {
		ptrace(PTRACE_TRACEME, 0, 0, 0);
		raise(SIGSTOP);
		mprotect(p, NPG * PG, PROT_READ);
		_exit(*(long *)word(p, 2) == 77 && *word(p, 3) == val(3) ? 0 : 1);
	}
	int st = 0;
	waitpid(c, &st, 0);
	errno = 0;
	long d = ptrace(PTRACE_PEEKDATA, c, word(p, 2), 0);
	CHECK(errno == 0 && (uint32_t)d == val(2), "ptrace reads %lx: %s", d, strerror(errno));
	CHECK(ptrace(PTRACE_POKEDATA, c, word(p, 2), 77L) == 0, "ptrace write: %s", strerror(errno));
	ptrace(PTRACE_CONT, c, 0, 0);
	waitpid(c, &st, 0);
	CHECK(st == 0, "the traced child: status %x", st);
	CHECK(mprotect(p, NPG * PG, PROT_READ) == 0 && lost(p, NPG) == 0, "the parent's page changed with the child's");
	munmap(p, NPG * PG);
}

static int child_own(uint32_t *p, size_t n)
{
	pid_t c = fork();
	if (c == 0) {
		int bad = mprotect(p, n * PG, PROT_NONE) || touch(word(p, 0), 0) != SEGV_ACCERR || mprotect(p, n * PG, RW) || lost(p, n);
		for (size_t i = 0; i < n; i++) *word(p, i) = 3;
		_exit(bad);
	}
	int st = -1;
	waitpid(c, &st, 0);
	return st;
}

static void t_fork(void *p, size_t n, const char *what)
{
	fill(p, n);
	CHECK(child_own(p, n) == 0, "%s: closed and opened in the child", what);
	CHECK(lost(p, n) == 0, "%s: the child wrote %zu pages of the parent", what, lost(p, n));
	fill(p, n);
	mprotect(p, n * PG, PROT_NONE);
	CHECK(child_own(p, n) == 0, "%s: closed before the fork", what);
	CHECK(touch(word(p, 1), 1) == SEGV_ACCERR, "%s: open in the parent after the fork", what);
	int go[2];
	if (pipe(go)) return;
	pid_t c = fork();                       /* and with the other side still there */
	if (c == 0) {
		char b;
		close(go[1]);
		if (read(go[0], &b, 1) < 0) _exit(2);
		_exit(mprotect(p, n * PG, PROT_READ) || lost(p, n));
	}
	close(go[0]);
	CHECK(mprotect(p, n * PG, RW) == 0 && lost(p, n) == 0, "%s: %zu pages lost in the parent", what, lost(p, n));
	for (size_t i = 0; i < n; i++) *word(p, i) = 4;
	close(go[1]);
	int st = -1;
	waitpid(c, &st, 0);
	CHECK(st == 0, "%s: the parent's stores reached the child, or it lost its pages: %x", what, st);
}

static void t_move(void)
{
	char *p = mmap(NULL, 3 * NPG * PG, RW, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	fill(p, NPG);
	mprotect(p, NPG * PG, PROT_NONE);
	char *q = mremap(p, NPG * PG, NPG * PG, MREMAP_MAYMOVE | MREMAP_FIXED, p + NPG * PG);
	CHECK(q == p + NPG * PG, "mremap of closed pages: %s", strerror(errno));
	if (q == MAP_FAILED) return;
	CHECK(touch(word(q, 0), 0) == SEGV_ACCERR, "mremap opened the pages");
	q = mremap(q, NPG * PG, 64 * PG, MREMAP_MAYMOVE);
	CHECK(q != MAP_FAILED, "mremap growing closed pages: %s", strerror(errno));
	if (q == MAP_FAILED) return;
	CHECK(mprotect(q, 64 * PG, RW) == 0 && lost(q, NPG) == 0 && *word(q, 40) == 0, "mremap: %zu pages lost", lost(q, NPG));

	mprotect(q, 64 * PG, PROT_NONE);
	CHECK(madvise(q, 2 * PG, MADV_DONTNEED) == 0, "MADV_DONTNEED of closed pages: %s", strerror(errno));
	mprotect(q, 64 * PG, RW);
	CHECK(*word(q, 0) == 0 && *word(q, 1) == 0 && *word(q, 2) == val(2), "MADV_DONTNEED: %x %x %x", *word(q, 0), *word(q, 1), *word(q, 2));
	munmap(q, 64 * PG);
}

static void t_huge(void)
{
	char *m = mmap(NULL, 2 * MB2, RW, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	char *p = (char *)(((uintptr_t)m + MB2 - 1) & ~(MB2 - 1));
	size_t n = MB2 / PG;
	uint32_t v;
	if (m == MAP_FAILED) { CHECK(0, "4 MB: %s", strerror(errno)); return; }
	madvise(p, MB2, MADV_HUGEPAGE);
	fill(p, n);
	madvise(p, MB2, MADV_COLLAPSE);   /* where the kernel has it: one 2 MB page from here on */
	CHECK(mprotect(p + 100 * PG, PG, PROT_NONE) == 0, "one page of a 2 MB page: %s", strerror(errno));
	CHECK(peek(word(p, 100), &v) == 0 && peek(word(p, 99), &v) == 1 && v == val(99) && peek(word(p, 101), &v) == 1 && v == val(101),
	      "one page of a 2 MB page closed: its neighbours");
	CHECK(mprotect(p, MB2, RW) == 0 && lost(p, n) == 0, "one page of a 2 MB page: %zu pages lost", lost(p, n));
	madvise(p, MB2, MADV_COLLAPSE);
	t_keep("2 MB page", p, n);
	fill(p, n);
	madvise(p, MB2, MADV_COLLAPSE);
	t_fork(p, n, "2 MB page");
	munmap(m, 2 * MB2);

	size_t g = 1ul << 30;             /* only where the machine keeps 1 GB pages */
	p = sizeof(long) == 8 ? mmap(NULL, g, RW, MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB | MAP_HUGE_1GB, -1, 0) : MAP_FAILED;
	if (p == MAP_FAILED) { puts("note: no 1 GB page to try"); return; }
	fill(p, 1);
	*word(p, g / PG - 1) = 6;
	errno = 0;
	CHECK(mprotect(p, PG, PROT_NONE) == -1 && errno == EINVAL, "part of a 1 GB page: %s", strerror(errno));
	CHECK(mprotect(p, g, PROT_NONE) == 0, "1 GB page: mprotect NONE: %s", strerror(errno));
	CHECK(touch(word(p, 0), 0) == SEGV_ACCERR && touch(word(p, 9999), 1) == SEGV_ACCERR, "1 GB page: still open");
	CHECK(mprotect(p, g, RW) == 0 && lost(p, 1) == 0 && *word(p, g / PG - 1) == 6, "1 GB page lost");
	munmap(p, g);
}

static volatile int stop;
static uint32_t *race_p;
static void *closer(void *a)
{
	while (!stop) { mprotect(race_p, NPG * PG, PROT_NONE); mprotect(race_p, NPG * PG, RW); }
	return a;
}

static void t_race(void)
{
	race_p = mmap(NULL, NPG * PG, RW, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	fill(race_p, NPG);
	pthread_t t[2];
	struct timespec a, b;
	int made = 0;
	for (; made < 2 && !pthread_create(&t[made], NULL, closer, NULL); made++) ;
	clock_gettime(CLOCK_MONOTONIC, &a);
	long bad = 0;
	uint32_t v = 0, seen = 0;
	do {
		for (size_t i = 0; i < NPG; i++) {
			int r = peek(word(race_p, i), &v);
			if (r < 0 || (r == 1 && v != val(i))) { bad++; seen = v; }
		}
		clock_gettime(CLOCK_MONOTONIC, &b);
	} while ((b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000 < 500);
	stop = 1;
	while (made) pthread_join(t[--made], NULL);
	CHECK(!bad, "%ld reads of a page being closed and opened were wrong, last %x", bad, seen);
	CHECK(mprotect(race_p, NPG * PG, RW) == 0 && lost(race_p, NPG) == 0, "pages lost after the race");
}

int main(void)
{
	t_kinds();
	t_others();
	t_fork(mmap(NULL, NPG * PG, RW, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), NPG, "small pages");
	t_move();
	t_huge();
	t_race();
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
