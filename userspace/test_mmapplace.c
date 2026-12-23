// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A mapping the kernel places never lands on one that is there already: not on
 * a region mremap grew where it was, not on one mapped at an address of the
 * program's own choice near the place the kernel fills next. Each region keeps
 * its bytes, and every new one starts as zeros. The same for pages of 2 MB,
 * which also replace nothing outside the range asked for (skipped where the
 * system has none to give). Of two threads that ask for one address with
 * MAP_FIXED_NOREPLACE, one gets it. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define NEW_MAPS    64
#define FIXED_GAPS  5
#define HUGE        (2UL << 20)
#define RACE_ROUNDS 20000
#define RACE_SECONDS 5   /* less of them where each hand-over waits for a busy CPU */

static long ps;
static int fails;

static int filled(const char *p, size_t n, char c)
{
	for (size_t i = 0; i < n; i++)
		if (p[i] != c) return 0;
	return 1;
}

static char *anon(void *at, size_t len, int flags)
{
	return mmap(at, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | flags, -1, 0);
}

/* NEW_MAPS regions of 3 pages where the kernel likes, none on [keep, keep+len),
 * which holds only the byte c */
static void crowd(const char *what, char *keep, size_t len, char c)
{
	char *m[NEW_MAPS];
	int n = 0, over = 0, dirty = 0;
	for (; n < NEW_MAPS; n++) {
		m[n] = anon(NULL, 3 * ps, 0);
		if (m[n] == MAP_FAILED) { printf("FAIL %s: mmap %d\n", what, n); fails++; break; }
		over += m[n] < keep + len && keep < m[n] + 3 * ps;
		dirty += !filled(m[n], 3 * ps, 0);
		memset(m[n], 'n', 3 * ps);
	}
	if (over) { printf("FAIL %s: %d new mappings lie on it\n", what, over); fails++; }
	if (dirty) { printf("FAIL %s: %d new mappings do not read as zeros\n", what, dirty); fails++; }
	if (!over && !filled(keep, len, c)) { printf("FAIL %s: its bytes changed\n", what); fails++; }
	while (n--) munmap(m[n], 3 * ps);
}

static void grown(void)
{
	char *a = anon(NULL, 2 * ps, 0);
	if (a == MAP_FAILED) { puts("FAIL mmap"); fails++; return; }
	memset(a, 'a', 2 * ps);
	char *g = mremap(a, 2 * ps, 100 * ps, MREMAP_MAYMOVE);
	if (g == MAP_FAILED || !filled(g, 2 * ps, 'a')) { puts("FAIL mremap"); fails++; return; }
	memset(g, 'g', 100 * ps);
	crowd("a region mremap grew", g, 100 * ps, 'g');
	munmap(g, 100 * ps);
}

/* free places on either side of the last one the kernel chose */
static void placed(void)
{
	static const int gap[FIXED_GAPS] = { 4, 10, 40, -10, -40 };
	for (int i = 0; i < FIXED_GAPS; i++) {
		char *x = anon(NULL, ps, 0);
		char *f = anon(x + gap[i] * ps, 5 * ps, MAP_FIXED_NOREPLACE);
		if (f == MAP_FAILED) { munmap(x, ps); continue; }   /* taken by something else */
		memset(f, 'f', 5 * ps);
		crowd("a region at a fixed address", f, 5 * ps, 'f');
		munmap(f, 5 * ps);
		munmap(x, ps);
	}
}

/* A page of the program's own at the end of each of the next blocks of 2 MB */
static void huge(void)
{
	enum { BLOCKS = 4 };
	char *x = anon(NULL, ps, 0), *k[BLOCKS];
	char *b = (char *)(((uintptr_t)x + HUGE) & ~(HUGE - 1));
	for (int i = 0; i < BLOCKS; i++) {
		k[i] = anon(b + (i + 1) * HUGE - ps, ps, MAP_FIXED_NOREPLACE);
		if (k[i] != MAP_FAILED) memset(k[i], 'k', ps);
	}
	char *h = anon(NULL, HUGE, MAP_HUGETLB);
	if (h == MAP_FAILED) { printf("no 2 MB pages here: %s\n", strerror(errno)); return; }
	if (!filled(h, HUGE, 0)) { puts("FAIL a 2 MB page does not read as zeros"); fails++; }
	memset(h, 'h', HUGE);
	for (int i = 0; i < BLOCKS; i++) {
		if (k[i] == MAP_FAILED) continue;
		if (!filled(k[i], ps, 'k')) { printf("FAIL a 2 MB page lies on page %d\n", i); fails++; }
	}
	munmap(h, HUGE);

	/* asked for one page above a block's start: refused, the page below stays */
	char *r = anon(NULL, 3 * HUGE, 0);
	char *a = (char *)(((uintptr_t)r + HUGE - 1) & ~(HUGE - 1));
	memset(a, 'a', ps);
	h = anon(a + ps, HUGE, MAP_HUGETLB | MAP_FIXED);
	if (h != MAP_FAILED || errno != EINVAL) { puts("FAIL MAP_HUGETLB at an address inside a block: not EINVAL"); fails++; }
	if (!filled(a, ps, 'a')) { puts("FAIL MAP_HUGETLB replaced memory below its range"); fails++; }
	munmap(r, 3 * HUGE);
	h = anon(a + ps, HUGE, MAP_HUGETLB | MAP_FIXED_NOREPLACE);
	if (h != MAP_FAILED || errno != EINVAL) { puts("FAIL the same with MAP_FIXED_NOREPLACE: not EINVAL"); fails++; }
	h = anon(a, HUGE - ps, MAP_HUGETLB | MAP_FIXED_NOREPLACE);
	if (h != a || !filled(a, HUGE, 0)) { puts("FAIL MAP_HUGETLB in a free block"); fails++; }
	memset(a, 'a', HUGE);
	h = anon(a, HUGE, MAP_HUGETLB | MAP_FIXED_NOREPLACE);
	if (h != MAP_FAILED || errno != EEXIST) { puts("FAIL MAP_HUGETLB over a block in use: not EEXIST"); fails++; }
	if (!filled(a, HUGE, 'a')) { puts("FAIL MAP_FIXED_NOREPLACE replaced a block in use"); fails++; }
	munmap(a, HUGE);
	for (int i = 0; i < BLOCKS; i++)
		if (k[i] != MAP_FAILED) munmap(k[i], ps);
	munmap(x, ps);
}

static char *race_at;
static int race_round, race_done, race_won;

static void race_try(void)
{
	if (anon(race_at, ps, MAP_FIXED_NOREPLACE) != MAP_FAILED)
		__atomic_add_fetch(&race_won, 1, __ATOMIC_SEQ_CST);
	__atomic_add_fetch(&race_done, 1, __ATOMIC_SEQ_CST);
}

static void *racer(void *arg)
{
	(void)arg;
	for (int i = 1, now; ; i++) {
		while ((now = __atomic_load_n(&race_round, __ATOMIC_SEQ_CST)) >= 0 && now < i) sched_yield();
		if (now < 0) return NULL;   /* enough */
		race_try();
	}
}

static void race(void)
{
	pthread_t t;
	int both = 0, none = 0;
	/* a hole of one page, too small for the thread's stack */
	char *around = mmap(NULL, 3 * ps, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	race_at = around + ps;
	munmap(race_at, ps);
	if (pthread_create(&t, NULL, racer, NULL)) { puts("FAIL thread"); fails++; return; }
	time_t end = time(NULL) + RACE_SECONDS;
	for (int i = 1; i <= RACE_ROUNDS && time(NULL) < end; i++) {
		race_done = race_won = 0;
		__atomic_store_n(&race_round, i, __ATOMIC_SEQ_CST);
		race_try();
		while (__atomic_load_n(&race_done, __ATOMIC_SEQ_CST) < 2) sched_yield();
		both += race_won > 1;
		none += race_won < 1;
		munmap(race_at, ps);
	}
	__atomic_store_n(&race_round, -1, __ATOMIC_SEQ_CST);
	pthread_join(t, NULL);
	munmap(around, 3 * ps);
	if (both) { printf("FAIL MAP_FIXED_NOREPLACE: both threads got the address, %d times\n", both); fails++; }
	if (none) { printf("FAIL MAP_FIXED_NOREPLACE: no thread got the free address, %d times\n", none); fails++; }
}

int main(void)
{
	ps = sysconf(_SC_PAGESIZE);
	setvbuf(stdout, NULL, _IOLBF, 0);
	grown();
	placed();
	huge();
	race();
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
