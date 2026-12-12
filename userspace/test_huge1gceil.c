/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The 1 GB hugepage window stays inside user space: a huge request is ENOMEM
 * and leaves no cursor past the top, and a later 1 GB mapping lands below
 * the top of user space. Needs ranix.hugepages1g >= 1 (the suite boots with 1); with no pool
 * the mappings fail and the test says so. x86_64. OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#ifndef MAP_HUGE_1GB
#define MAP_HUGE_1GB (30 << 26)
#endif
#define USER_END 0x800000000000UL
#define G1 (1UL << 30)

int main(void)
{
	int fails = 0;
	int fl = MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB | MAP_HUGE_1GB;
	void *big = mmap(NULL, 1UL << 46, PROT_READ | PROT_WRITE, fl, -1, 0);
	if (big != MAP_FAILED) { printf("FAIL a 64 TB 1 GB-page mapping was given, at %p\n", big); fails++; munmap(big, 1UL << 46); }
	void *p = mmap(NULL, G1, PROT_READ | PROT_WRITE, fl, -1, 0);
	if (p == MAP_FAILED) {
		printf("%s 1 GB page after a failed huge request: %s\n", errno == ENOMEM ? "info: no pool or window left," : "FAIL", strerror(errno));
		if (errno != ENOMEM) fails++;
	} else {
		if ((uintptr_t)p + G1 > USER_END) { printf("FAIL a 1 GB page at %p, past user space\n", p); fails++; }
		else *(volatile char *)p = 1;
		munmap(p, G1);
	}
	errno = 0;
	void *fx = mmap((void *)(USER_END - G1), 2 * G1, PROT_READ, fl | MAP_FIXED, -1, 0);
	if (fx != MAP_FAILED) { printf("FAIL a fixed 1 GB mapping across the top of user space was given\n"); fails++; }
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
