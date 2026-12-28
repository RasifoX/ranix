/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A mapping of a file shows what the file has, whichever way it got there. On ext4 a
 * page of a hole read through a mapping stayed zeros after a pwrite to it, for good:
 * containerd's database (bbolt) read zeros for a page it had just written and died.
 * Here: a hole read, then filled by pwrite, by another mapping, by a preallocated
 * block's first write; the rest of the last page; punch hole and truncate below a
 * mapping; a mapping made writable by mprotect; a private mapping's own copy, which
 * stays; msync and fsync; bbolt's and LMDB's ways with a file; and a reader faulting
 * pages, and a fork copying them, while a writer fills them. Usage: test_mapcoherent [dir...]. OK, or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define PG 4096
#define N 64
static int bad, shown;
static const char *how, *dir;
static char b[PG], path[300];

static void fail(const char *what, int pg, int got, int want)
{
	bad = 1;
	if (shown++ < 40) printf("FAIL %s: %s: %s: page %d has %d, not %d (%s)\n", dir, how, what, pg, got, want, strerror(errno));
}
static int newf(const char *n)
{
	how = n;
	errno = 0;
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) fail("open", 0, 0, 0);
	return fd;
}
static void put(int fd, int pg, int v)
{
	memset(b, v, PG);
	if (pwrite(fd, b, PG, (off_t)pg * PG) != PG) fail("pwrite", pg, 0, v);
}
static void see(const char *what, volatile char *m, int pg, int v)
{
	volatile char *p = m + (size_t)pg * PG;
	if (p[0] != v || p[PG / 2] != v || p[PG - 1] != v) fail(what, pg, p[0], v);
}
static void rd(const char *what, int fd, int pg, int v)
{
	char c[PG];
	if (pread(fd, c, PG, (off_t)pg * PG) != PG || c[0] != v || c[PG - 1] != v) fail(what, pg, c[0], v);
}
static char *map(int fd, int prot, int fl)
{
	char *m = mmap(NULL, N * PG, prot, fl, fd, 0);
	if (m == MAP_FAILED) { fail("mmap", 0, 0, 0); exit(1); }
	return m;
}

static void holes(int prot, int fl, const char *n)
{
	int fd = newf(n);
	if (ftruncate(fd, N * PG)) fail("ftruncate", 0, 0, 0);
	char *m = map(fd, prot, fl);
	for (int i = 0; i < N; i++) see("hole", m, i, 0);
	for (int i = 0; i < N; i += 2) put(fd, i, 1 + i % 100);
	for (int i = 0; i < N; i++) see("after pwrite", m, i, i & 1 ? 0 : 1 + i % 100);
	if (lseek(fd, PG + 100, SEEK_SET) < 0 || write(fd, "x", 1) != 1) fail("write", 1, 0, 0);
	if (m[PG + 100] != 'x' || m[PG + 101] || m[PG + 99]) fail("a byte", 1, m[PG + 100], 'x');
	fsync(fd);
	for (int i = 0; i < N; i += 2) { see("after fsync", m, i, 1 + i % 100); put(fd, i, 7); see("over it", m, i, 7); }
	munmap(m, N * PG);
	close(fd);
}

static void two_maps(void)
{
	int fd = newf("two mappings"), fd2 = open(path, O_RDWR);
	if (ftruncate(fd, N * PG)) fail("ftruncate", 0, 0, 0);
	char *r = map(fd, PROT_READ, MAP_SHARED), *w = map(fd2, PROT_READ | PROT_WRITE, MAP_SHARED), *p = map(fd, PROT_READ | PROT_WRITE, MAP_PRIVATE);
	for (int i = 0; i < 16; i++) { see("hole", r, i, 0); see("private hole", p, i, 0); }
	memset(p + 5 * PG, 55, PG);                          /* its own from here on */
	for (int i = 0; i < 16; i++) memset(w + i * PG, 20 + i, PG);
	for (int i = 0; i < 16; i++) {
		see("the other's store", r, i, 20 + i);
		see("private", p, i, i == 5 ? 55 : 20 + i);
		rd("read", fd, i, 20 + i);
	}
	if (fork() == 0) { memset(w + 20 * PG, 77, PG); _exit(0); }
	see("hole", r, 21, 0);
	wait(NULL);
	see("a child's store", r, 20, 77);
	rd("read of it", fd2, 20, 77);
	msync(w, N * PG, MS_SYNC);
	munmap(w, N * PG);
	put(fd2, 5, 9);
	see("over", r, 5, 9);
	see("private copy", p, 5, 55);
	munmap(r, N * PG);
	munmap(p, N * PG);
	close(fd);
	close(fd2);
}

static void prealloc(void)
{
	int fd = newf("fallocate");
	if (fallocate(fd, 0, 0, N * PG)) { close(fd); return; }      /* not there (ext2, FAT) */
	char *m = map(fd, PROT_READ, MAP_SHARED);
	for (int i = 0; i < N; i++) see("unwritten", m, i, 0);
	for (int i = 0; i < N; i += 3) put(fd, i, 3);
	for (int i = 0; i < N; i++) see("written", m, i, i % 3 ? 0 : 3);
	munmap(m, N * PG);
	close(fd);
	fd = newf("fallocate after the read");
	if (ftruncate(fd, N * PG)) fail("ftruncate", 0, 0, 0);
	m = map(fd, PROT_READ, MAP_SHARED);
	for (int i = 0; i < N; i++) see("hole", m, i, 0);
	if (fallocate(fd, 0, 0, N * PG)) fail("fallocate", 0, 0, 0);
	for (int i = 0; i < N; i++) { see("unwritten", m, i, 0); put(fd, i, 4); see("written", m, i, 4); }
	munmap(m, N * PG);
	close(fd);
}

static void punch(void)
{
	int fd = newf("punch hole");
	for (int i = 0; i < N; i++) put(fd, i, 11);
	fsync(fd);
	char *r = map(fd, PROT_READ, MAP_SHARED), *w = map(fd, PROT_READ | PROT_WRITE, MAP_SHARED), *p = map(fd, PROT_READ | PROT_WRITE, MAP_PRIVATE);
	for (int i = 0; i < N; i++) { see("before", r, i, 11); see("before", w, i, 11); see("before", p, i, 11); }
	memset(p + 9 * PG, 44, PG);
	w[10 * PG] = 12;
	if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 8 * PG, 8 * PG) == 0) {
		for (int i = 7; i < 17; i++) {
			int v = i < 8 || i > 15 ? 11 : 0;
			see("punched", r, i, v);
			if (i != 12) see("punched", w, i, v);        /* 12: not touched before the store below */
			see("punched, private", p, i, i == 9 ? 44 : v);
		}
		put(fd, 11, 13);
		see("filled again", r, 11, 13);
		see("filled again", w, 11, 13);
		memset(w + 12 * PG, 14, PG);
		see("stored again", r, 12, 14);
		rd("read of it", fd, 12, 14);
		/* parts of two pages and one whole */
		if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 20 * PG + 100, 2 * PG)) fail("punch", 20, 0, 0);
		if (r[20 * PG + 99] != 11 || r[20 * PG + 100] || r[21 * PG] || r[22 * PG + 99] || r[22 * PG + 100] != 11) fail("parts", 20, r[20 * PG + 100], 0);
		fsync(fd);
		rd("after fsync", fd, 12, 14);
	}
	munmap(r, N * PG);
	munmap(w, N * PG);
	munmap(p, N * PG);
	close(fd);
}

static void ends(void)
{
	int fd = newf("the last page");
	if (pwrite(fd, "abc", 3, 0) != 3) fail("pwrite", 0, 0, 0);
	char *r = map(fd, PROT_READ, MAP_SHARED), *w = map(fd, PROT_READ | PROT_WRITE, MAP_SHARED);
	if (r[0] != 'a' || r[3] || r[PG - 1]) fail("past the end", 0, r[3], 0);
	put(fd, 0, 5);
	put(fd, 1, 6);
	see("grown", r, 0, 5);
	see("grown", w, 1, 6);
	if (ftruncate(fd, PG + 10)) fail("ftruncate", 1, 0, 0);
	if (r[PG + 9] != 6 || r[PG + 10] || r[2 * PG - 1]) fail("cut", 1, r[PG + 10], 0);
	if (ftruncate(fd, 4 * PG)) fail("ftruncate", 4, 0, 0);
	see("grown hole", r, 3, 0);
	if (r[PG + 10]) fail("grown", 1, r[PG + 10], 0);
	put(fd, 3, 8);
	see("filled", r, 3, 8);
	if (ftruncate(fd, 0) || ftruncate(fd, 4 * PG)) fail("ftruncate", 0, 0, 0);
	for (int i = 0; i < 4; i++) see("cut to nothing", r, i, 0);
	for (int i = 0; i < 4; i++) { put(fd, i, 30 + i); see("filled", r, i, 30 + i); see("filled", w, i, 30 + i); }
	if (ftruncate(fd, 0) || pwrite(fd, "hole", 4, 6 * PG) != 4) fail("sparse", 0, 0, 0);
	see("sparse", r, 2, 0);
	put(fd, 2, 40);
	see("sparse, filled", r, 2, 40);
	munmap(r, N * PG);
	munmap(w, N * PG);
	close(fd);
}

static void protect(void)
{
	int fd = newf("mprotect");
	if (ftruncate(fd, N * PG)) fail("ftruncate", 0, 0, 0);
	for (int i = 32; i < N; i++) put(fd, i, 2);
	fsync(fd);
	char *m = map(fd, PROT_READ, MAP_SHARED), *r = map(fd, PROT_READ, MAP_SHARED);
	for (int i = 0; i < N; i++) { see("read", m, i, i < 32 ? 0 : 2); see("read", r, i, i < 32 ? 0 : 2); }
	if (mprotect(m, N * PG, PROT_READ | PROT_WRITE)) fail("mprotect", 0, 0, 0);
	for (int i = 0; i < N; i += 2) memset(m + i * PG, 60, PG);
	for (int i = 0; i < N; i++) {
		int v = i & 1 ? i < 32 ? 0 : 2 : 60;
		see("stored", m, i, v);
		see("other mapping", r, i, v);
		rd("file", fd, i, v);
	}
	msync(m, N * PG, MS_SYNC);
	fsync(fd);
	posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
	munmap(m, N * PG);
	munmap(r, N * PG);
	posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
	for (int i = 0; i < N; i++) rd("file after", fd, i, i & 1 ? i < 32 ? 0 : 2 : 60);
	close(fd);
}

/* bbolt: map ahead, grow, pwrite, fdatasync, read by the map; two meta pages in turn.
 * LMDB: the same with a map that is written, and one process reading while one writes */
static void bolt(int prot, const char *n)
{
	int fd = newf(n), got[N] = { 0 };
	for (int i = 0; i < 4; i++) put(fd, i, 1);
	fdatasync(fd);
	char *m = map(fd, prot, MAP_SHARED);
	madvise(m, N * PG, MADV_RANDOM);
	if (ftruncate(fd, N * PG)) fail("ftruncate", 0, 0, 0);
	unsigned s = 7;
	for (int t = 0; t < 300; t++) {
		int v = 1 + t % 120, a[3];
		for (int k = 0; k < 3; k++) {
			s = s * 1103515245u + 12345u;
			a[k] = 2 + (s >> 16) % (N - 2);
			see("page before", m, a[k], a[k] < 4 && !got[a[k]] ? 1 : got[a[k]]);
			if ((prot & PROT_WRITE) && k == 1) memset(m + a[k] * PG, v, PG);
			else put(fd, a[k], v);
			got[a[k]] = v;
		}
		if (t % 16 == 0) fdatasync(fd);
		put(fd, t & 1, v);
		see("meta", m, t & 1, v);
		for (int k = 0; k < 3; k++) { see("page after", m, a[k], got[a[k]]); rd("file", fd, a[k], got[a[k]]); }
	}
	munmap(m, N * PG);
	close(fd);
}

/* The reader's fault may have the hole's zeros in hand while the writer fills it. */
static int rfd, stop;
static volatile int filled, rounds;
static char *rm;
static void *writer(void *a)
{
	char c[PG];
	(void)a;
	memset(c, 1, PG);
	for (int r = 0; r < 400; r++) {
		for (int i = 0; i < N; i++) {
			if (pwrite(rfd, c, PG, (off_t)i * PG) != PG) fail("pwrite", i, 0, 1);
			__atomic_store_n(&filled, i + 1, __ATOMIC_RELEASE);
			if (rm[(size_t)i * PG + 8] != 1) fail("own write", i, rm[(size_t)i * PG + 8], 1);
		}
		for (int i = 0; i < N; i++) if (rm[(size_t)i * PG] != 1) fail("raced", i, rm[(size_t)i * PG], 1);
		__atomic_store_n(&filled, 0, __ATOMIC_RELEASE);
		if (ftruncate(rfd, 0) || ftruncate(rfd, N * PG)) fail("ftruncate", 0, 0, 0);
	}
	stop = 1;
	return NULL;
}
static void *reader(void *a)
{
	unsigned s = (unsigned)(uintptr_t)a;
	char c;
	while (!stop) {
		s = s * 1103515245u + 12345u;
		int d = open("/dev/null", O_WRONLY);
		for (int k = 0; k < 64 && !stop; k++)            /* by the kernel: the file is cut to nothing at times */
			if (write(d, rm + (size_t)((filled + (s >> 16) % 3 + k) % N) * PG, 1) < 0 && errno != EFAULT) fail("reader", k, 0, 0);
		close(d);
		int e[2];
		if (pipe(e)) continue;
		for (int k = 0; k < 16; k++) if (write(e[1], rm + (size_t)((filled + k) % N) * PG, 1) == 1 && read(e[0], &c, 1) != 1) fail("pipe", k, 0, 0);
		close(e[0]);
		close(e[1]);
	}
	return NULL;
}
static void race(void)
{
	pthread_t t[4];
	rfd = newf("race");
	stop = filled = 0;
	if (ftruncate(rfd, N * PG)) fail("ftruncate", 0, 0, 0);
	rm = map(rfd, PROT_READ, MAP_SHARED);
	pthread_create(&t[0], NULL, writer, NULL);
	for (int i = 1; i < 4; i++) pthread_create(&t[i], NULL, reader, (void *)(uintptr_t)i);
	for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
	munmap(rm, N * PG);
	close(rfd);
}

/* A child made while the holes are filled: it has the pages of the moment of the copy. */
static void *filler(void *a)
{
	char c[PG];
	memset(c, 1, PG);
	for (int i = 0; i < N; i++) if (pwrite(rfd, c, PG, (off_t)i * PG) != PG) fail("pwrite", i, 0, 1);
	__atomic_store_n((int *)a, 1, __ATOMIC_RELEASE);
	return NULL;
}
static void forks(void)
{
	rfd = newf("fork");
	rm = map(rfd, PROT_READ, MAP_SHARED);
	int *done = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	for (int r = 0; r < 300; r++) {
		pthread_t t;
		pid_t k[3];
		*done = 0;
		if (ftruncate(rfd, 0) || ftruncate(rfd, N * PG)) fail("ftruncate", 0, 0, 0);
		for (int i = 0; i < N; i++) see("hole", rm, i, 0);
		pthread_create(&t, NULL, filler, done);
		for (int j = 0; j < 3; j++)
			if ((k[j] = fork()) == 0) {
				while (!__atomic_load_n(done, __ATOMIC_ACQUIRE)) usleep(50);
				for (int i = 0; i < N; i++) if (rm[(size_t)i * PG] != 1) _exit(1);
				_exit(0);
			}
		for (int j = 0; j < 3; j++) {
			int st = -1;
			waitpid(k[j], &st, 0);
			if (st) fail("the child's page", 0, st, 0);
		}
		pthread_join(t, NULL);
	}
	munmap(done, PG);
	munmap(rm, N * PG);
	close(rfd);
}

int main(int c, char **a)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	static char *def[] = { "/tmp" };
	char **d = c > 1 ? a + 1 : def;
	for (int i = 0; i < (c > 1 ? c - 1 : 1); i++) {
		dir = d[i];
		snprintf(path, sizeof path, "%s/mapcoherent", dir);
		holes(PROT_READ, MAP_SHARED, "shared");
		holes(PROT_READ, MAP_PRIVATE, "private");
		holes(PROT_READ | PROT_WRITE, MAP_SHARED, "shared, writable");
		holes(PROT_READ | PROT_WRITE, MAP_PRIVATE, "private, writable");
		two_maps();
		prealloc();
		punch();
		ends();
		protect();
		bolt(PROT_READ, "bbolt");
		bolt(PROT_READ | PROT_WRITE, "lmdb");
		race();
		forks();
		unlink(path);
	}
	puts(bad ? "FAIL" : "OK");
	return bad;
}
