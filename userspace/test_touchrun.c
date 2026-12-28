/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* First touches in order may bring several pages at once. Whatever comes along must
 * be zero, stay inside its region, leave alone what is there already, and be counted
 * and given back; a program that jumps about gets no page it did not touch. */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#define PG 4096UL
static int bad;
#define CHECK(c, ...) do { if (!(c)) { printf("line %d: ", __LINE__); printf(__VA_ARGS__); puts(""); bad++; } } while (0)

static long rss(void)
{
	long a = 0, r = 0;
	FILE *f = fopen("/proc/self/statm", "r");
	if (f) { if (fscanf(f, "%ld %ld", &a, &r) != 2) r = 0; fclose(f); }
	return r;
}

static long faults(void) { struct rusage u; getrusage(RUSAGE_SELF, &u); return u.ru_minflt; }

/* Linux takes one page at a time here unless it is set to do more */
static int is_ranix(void)
{
	char b[256] = "";
	FILE *f = fopen("/proc/version", "r");
	if (f) { if (!fgets(b, sizeof b, f)) b[0] = 0; fclose(f); }
	return strstr(b, "anix") != NULL;
}

static char *map(size_t n, int prot)
{
	char *m = mmap(NULL, n * PG, prot, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (m == MAP_FAILED) { puts("FAIL mmap"); exit(1); }
	madvise(m, n * PG, MADV_NOHUGEPAGE);   /* Linux: no 2 MB pages here */
	return m;
}

static int in_core(char *m, size_t n)
{
	unsigned char v[1024];
	int c = 0;
	if (mincore(m, n * PG, v)) return -1;
	for (size_t i = 0; i < n; i++) c += v[i] & 1;
	return c;
}

static int all(const char *p, int c) { for (size_t i = 0; i < PG; i++) if (p[i] != c) return 0; return 1; }

static void *walker(void *arg)
{
	char *m = arg;
	for (size_t i = 0; i < 512; i++) {
		if (!all(m + i * PG, 0)) return (void *)1;
		memset(m + i * PG, (int)(i & 63) + 1, PG);
	}
	for (size_t i = 0; i < 512; i++) if (!all(m + i * PG, (int)(i & 63) + 1)) return (void *)2;
	return NULL;
}

int main(void)
{
	/* dirty pages go back first, so that one not cleared would show */
	char *d = map(1024, PROT_READ | PROT_WRITE);
	memset(d, 0xA5, 1024 * PG);
	munmap(d, 1024 * PG);

	long r0 = rss();
	char *m = map(1024, PROT_READ | PROT_WRITE);
	long f0 = faults();
	int ahead = 0;
	for (size_t i = 0; i < 1024; i++) {
		m[i * PG + 7] = (char)i;
		if (i == 100) ahead = in_core(m, 1024) - 101;
		CHECK(m[i * PG + 6] == 0 && m[i * PG + PG - 1] == 0, "page %zu not zero", i);
	}
	f0 = faults() - f0;
	printf("%ld faults for 1024 pages in order, %d there ahead of page 101\n", f0, ahead);
	CHECK(f0 >= 1024 && f0 < 1100, "%ld faults counted for 1024 pages", f0);
	CHECK(!is_ranix() || ahead > 0, "the pages came one at a time");
	for (size_t i = 0; i < 1024; i++) { m[i * PG + 7] ^= (char)i; CHECK(all(m + i * PG, 0), "page %zu lost", i); }
	CHECK(in_core(m, 1024) == 1024, "%d of 1024 in memory", in_core(m, 1024));
	munmap(m, 1024 * PG);
	CHECK(rss() - r0 < 64, "%ld pages not given back", rss() - r0);

	/* jumping about: only what was touched */
	m = map(1024, PROT_READ | PROT_WRITE);
	for (size_t i = 0; i < 1024; i += 8) m[(i * 5 % 1024) * PG] = 1;
	CHECK(in_core(m, 1024) == 128, "%d pages for 128 touched", in_core(m, 1024));
	munmap(m, 1024 * PG);

	/* up to 16 pages in order: exactly those; then at most an eighth more */
	m = map(256, PROT_READ | PROT_WRITE);
	for (int i = 0; i < 256; i++) {
		m[i * PG] = 1;
		int have = in_core(m, 256), most = i + 1 + (i < 16 ? 0 : i / 8);
		CHECK(have >= i + 1 && have <= most, "%d pages for %d touched", have, i + 1);
	}
	munmap(m, 256 * PG);

	/* never more than was touched already */
	m = map(1024, PROT_READ | PROT_WRITE);
	for (size_t i = 0; i < 40; i++) { m[i * PG] = 1; int c = in_core(m, 1024); CHECK(c <= 2 * (int)(i + 1) + 1, "%d pages after %zu", c, i + 1); }
	munmap(m, 1024 * PG);

	/* a page in the way, a closed one, another region behind, and what was dropped */
	m = map(64, PROT_READ | PROT_WRITE);
	memset(m + 20 * PG, 'x', PG);
	mprotect(m + 40 * PG, PG, PROT_NONE);
	mprotect(m + 60 * PG, 4 * PG, PROT_READ);
	for (size_t i = 0; i < 60; i++) if (i != 20 && i != 40) m[i * PG] = 'a';
	CHECK(all(m + 20 * PG, 'x'), "a page in the way was replaced");
	mprotect(m + 40 * PG, PG, PROT_READ | PROT_WRITE);
	CHECK(all(m + 40 * PG, 0), "the closed page is not zero");
	int p[2]; if (pipe(p)) return 1;
	CHECK(read(p[0], m + 60 * PG, 0) == 0, "pipe");
	if (write(p[1], "y", 1) != 1) return 1;
	CHECK(read(p[0], m + 60 * PG, 1) < 0, "a read-only page became writable");
	madvise(m, 60 * PG, MADV_DONTNEED);
	for (size_t i = 0; i < 60; i++) { CHECK(all(m + i * PG, 0), "page %zu after MADV_DONTNEED", i); m[i * PG] = 'b'; }

	/* a child writes over its parent's pages, and on past them */
	pid_t k = fork();
	if (!k) {
		for (size_t i = 0; i < 60; i++) { if (m[i * PG] != 'b') _exit(1); m[i * PG] = 'c'; }
		_exit(0);
	}
	int st; waitpid(k, &st, 0);
	CHECK(st == 0, "child: %x", st);
	for (size_t i = 0; i < 60; i++) CHECK(m[i * PG] == 'b', "the child wrote into page %zu", i);
	munmap(m, 64 * PG);

	/* threads side by side in one region, each in order */
	m = map(8 * 512, PROT_READ | PROT_WRITE);
	pthread_t t[8];
	for (int i = 0; i < 8; i++) pthread_create(&t[i], NULL, walker, m + (size_t)i * 512 * PG);
	for (int i = 0; i < 8; i++) { void *r; pthread_join(t[i], &r); CHECK(!r, "thread %d: %ld", i, (long)r); }
	munmap(m, 8 * 512 * PG);

	/* the end of the region is the end */
	m = map(33, PROT_READ | PROT_WRITE);
	munmap(m + 32 * PG, PG);
	for (size_t i = 0; i < 32; i++) m[i * PG] = 1;
	CHECK(mmap(m + 32 * PG, PG, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == m + 32 * PG && all(m + 32 * PG, 0), "past the end");
	puts(bad ? "FAIL" : "OK");
	return bad != 0;
}
