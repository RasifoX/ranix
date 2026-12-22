/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Where the page map goes at boot (include/kernel/mm/bootmap.h): the layout that
 * lost its initramfs on 12-22 (UEFI, 8 GB, GRUB's module 18 MB behind the kernel),
 * then random layouts against a search of every page. */
#include <stdio.h>
#include <stdlib.h>
#include <kernel/mm/bootmap.h>

static int by_start(const void *a, const void *b)
{
	const uint64_t *x = a, *y = b;
	return x[0] < y[0] ? -1 : x[0] > y[0];
}

static uint64_t lowest(uint64_t ram[][2], int nram, uint64_t lo, uint64_t size, uint64_t exc[][2], int n)
{
	uint64_t at = BOOT_NOFIT;
	for (int i = 0; i < nram; i++) {
		uint64_t a = boot_fit(ram[i][0], ram[i][1], lo, size, exc, n);
		if (a < at) at = a;
	}
	return at;
}

int main(void)
{
	uint64_t ram[4][2] = { { 0x100000, 0x700000 }, { 0x900000, 0x7e000000 - 0x900000 }, { 0x100000000, 0x16a000000 } };
	uint64_t exc[8][2] = { { 0x1200000, 0x1201000 }, { 0x1dc1000, 0xb576c00 } };
	uint64_t at = lowest(ram, 3, 0xc0d000, 0x26a0000, exc, 2);
	int fails = at != 0xb577000;
	if (fails) printf("FAIL: the map went to %#llx\n", (unsigned long long)at);

	srand(1);
	for (int t = 0; t < 300000 && fails < 5; t++) {
		enum { PAGES = 96 };
		int nram = 1 + rand() % 3, n = rand() % 6;
		uint64_t end = 0, lo = rand() % PAGES * 4096, size = (uint64_t)(1 + rand() % 24) * 4096, want = BOOT_NOFIT;
		for (int i = 0; i < nram; i++) {   /* in any order of size, not page-aligned */
			ram[i][0] = end + rand() % 20 * 4096 + (rand() % 3 ? 0 : rand() % 4096);
			ram[i][1] = 1 + rand() % (40 * 4096);
			end = ram[i][0] + ram[i][1];
		}
		for (int i = 0; i < n; i++) {
			exc[i][0] = rand() % (PAGES * 4096);
			exc[i][1] = exc[i][0] + 1 + rand() % (12 * 4096);
		}
		qsort(exc, n, sizeof exc[0], by_start);
		for (uint64_t a = lo; a < end && want == BOOT_NOFIT; a += 4096) {
			int in = 0, hit = 0;
			for (int i = 0; i < nram; i++) in |= a >= ram[i][0] && a + size <= ram[i][0] + ram[i][1];
			for (int i = 0; i < n; i++) hit |= exc[i][0] < a + size && exc[i][1] > a;
			if (in && !hit) want = a;
		}
		at = lowest(ram, nram, lo, size, exc, n);
		if (at != want) {
			printf("FAIL: layout %d: %#llx, the search finds %#llx\n", t, (unsigned long long)at, (unsigned long long)want);
			fails++;
		}
	}
	printf(fails ? "host_bootmap: %d FAIL\n" : "host_bootmap: OK\n", fails);
	return fails != 0;
}
