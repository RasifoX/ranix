/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* kernel/lib/memranges.c against a model, one byte per page: random adds, cuts
 * and takes at byte addresses; the set stays sorted with a gap between any two
 * ranges, take gives the highest place there is, and a full set loses the
 * smallest range and says how much. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <kernel/lib/memranges.h>

#define P MEMRANGES_PAGE
#define PAGES 4096
static unsigned char model[PAGES];
static memranges_t m;
static int fails;
#define T(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static void compare(const char *what, int op)
{
	static unsigned char got[PAGES];
	memset(got, 0, sizeof got);
	uint64_t bytes = 0;
	for (int i = 0; i < m.n; i++) {
		T(m.r[i].lo < m.r[i].hi, "%s %d: range %d is empty", what, op, i);
		T(!i || m.r[i - 1].hi < m.r[i].lo, "%s %d: ranges %d and %d touch", what, op, i - 1, i);
		for (uint64_t p = m.r[i].lo / P; p < m.r[i].hi / P && p < PAGES; p++) got[p] = 1;
		bytes += m.r[i].hi - m.r[i].lo;
	}
	T(!memcmp(got, model, PAGES), "%s %d: not the model's pages", what, op);
	T(memranges_bytes(&m) == bytes, "%s %d: bytes", what, op);
}

/* the highest run of n free pages that ends at or below page top, or -1 */
static long model_take(long n, long top)
{
	long run = 0;
	for (long p = top - 1; p >= 0; p--) {
		run = model[p] ? run + 1 : 0;
		if (run == n) return p;
	}
	return -1;
}

int main(void)
{
	srand(11);
	for (int op = 0; op < 60000 && fails < 10; op++) {
		uint64_t a = (uint64_t)(rand() % PAGES) * P + (rand() % 3 ? 0 : (uint64_t)(rand() % 4096));
		uint64_t s = (uint64_t)(rand() % 60) * P + (rand() % 3 ? 0 : (uint64_t)(rand() % 4096));
		if (a + s > PAGES * P) s = PAGES * P - a;
		int what = rand() % 5;
		if (what < 2) {
			memranges_add(&m, a, s);
			for (uint64_t p = (a + P - 1) / P; (p + 1) * P <= a + s; p++) model[p] = 1;
			compare("add", op);
		} else if (what < 4) {
			memranges_cut(&m, a, s);
			for (uint64_t p = a / P; s && p * P < a + s; p++) model[p] = 0;
			compare("cut", op);
		} else {
			long want = model_take((long)((s + P - 1) / P), (long)(a / P));
			uint64_t got = memranges_take(&m, s, a);
			if (!s) want = 0;
			T(got == (want < 0 ? 0 : (uint64_t)want * P), "take %d: 0x%llx, model page %ld", op, (unsigned long long)got, want);
			if (s && got) memset(model + got / P, 0, (s + P - 1) / P);
			compare("take", op);
		}
		if (m.n > MEMRANGES - 3) { memset(&m, 0, sizeof m); memset(model, 0, sizeof model); }
	}
	T(!m.lost, "a set that was never full lost %llu bytes", (unsigned long long)m.lost);

	/* full: MEMRANGES single and double pages, then one more hole in a large range */
	memset(&m, 0, sizeof m);
	for (int i = 0; i < MEMRANGES - 1; i++) memranges_add(&m, (uint64_t)i * 4 * P, (i == 7 ? 1 : 2) * P);
	memranges_add(&m, 1ULL << 30, 1ULL << 20);
	uint64_t had = memranges_bytes(&m);
	T(m.n == MEMRANGES && !m.lost, "%d ranges, %llu lost", m.n, (unsigned long long)m.lost);
	memranges_cut(&m, (1ULL << 30) + 16 * P, P);
	T(m.n == MEMRANGES && m.lost == P, "full: %d ranges, %llu lost", m.n, (unsigned long long)m.lost);
	T(memranges_bytes(&m) == had - 2 * P, "full: bytes");
	T(m.r[MEMRANGES - 1].hi == (1ULL << 30) + (1ULL << 20) && m.r[MEMRANGES - 2].hi == (1ULL << 30) + 16 * P, "full: the large range's two parts");
	memranges_add(&m, 1ULL << 40, P);              /* the smallest itself: not taken in */
	T(m.lost == 2 * P && m.r[MEMRANGES - 1].hi < 1ULL << 40, "full: a new smallest range");

	/* a PC with UEFI and 8 GB, GRUB's module 18 MB behind the kernel: its page
	 * array (39 MB) once went over the initramfs */
	static const uint64_t ram[3][2] = { { 0x100000, 0x700000 }, { 0x900000, 0x7e000000 - 0x900000 }, { 1ULL << 32, 0x16a000000 } };
	const uint64_t used[3][2] = { { 0, 0xc0d000 }, { 0x1200000, 0x1000 }, { 0x1dc1000, 0xb576c00 - 0x1dc1000 } }, size = 0x26a0000;
	for (int low = 0; low < 2; low++) {             /* above 4 GB, and with no RAM there */
		memset(&m, 0, sizeof m);
		for (int i = 0; i < 3 - low; i++) memranges_add(&m, ram[i][0], ram[i][1]);
		for (int i = 0; i < 3; i++) memranges_cut(&m, used[i][0], used[i][1]);
		uint64_t at = memranges_take(&m, size, ~0ULL);
		T(at == (low ? 0x7e000000 : (1ULL << 32) + 0x16a000000) - size, "the page array went to 0x%llx", (unsigned long long)at);
		for (int i = 0; i < 3; i++) T(at >= used[i][0] + used[i][1] || at + size <= used[i][0], "the page array lies over part %d", i);
	}

	/* the top of the address space does not wrap */
	memset(&m, 0, sizeof m);
	memranges_add(&m, 1ULL << 46, 1ULL << 30);
	T(memranges_take(&m, 5000, ~0ULL) == (1ULL << 46) + (1ULL << 30) - 2 * P, "take below no limit");
	T(!memranges_take(&m, 1ULL << 31, ~0ULL), "more than there is");
	printf(fails ? "host_memranges: %d FAILED\n" : "host_memranges: OK\n", fails);
	return !!fails;
}
