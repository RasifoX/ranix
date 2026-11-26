/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What munmap gives back is there for the next mmap: 32 rounds of a 256 MB
 * map and unmap (8 GB in all) fit in any address space, also 2 GB of mips
 * user space. Ranix's cursor only went up: on the modem a loop of 16 MB
 * pairs ran past 0x80000000 and faulted in kernel space. Each round writes
 * the first and the last page (the map is really there, and on nothing else)
 * and a small mapping made before the loop keeps its contents. Prints OK or
 * FAIL lines. */
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#define BIG   (256UL << 20)
#define ROUNDS 32

int main(void)
{
	int fails = 0;
	char *keep = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (keep == MAP_FAILED) { puts("FAIL mmap keep"); return 1; }
	strcpy(keep, "kept");
	for (int r = 0; r < ROUNDS; r++) {
		char *m = mmap(NULL, BIG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (m == MAP_FAILED) { printf("FAIL round %d: mmap of 256 MB failed\n", r); fails++; break; }
		if ((unsigned long)m + BIG - 1 < (unsigned long)m) { printf("FAIL round %d: wraps\n", r); fails++; break; }
		m[0] = 1; m[BIG - 1] = 2;
		if (m[0] != 1 || m[BIG - 1] != 2) { printf("FAIL round %d: stores lost\n", r); fails++; }
		if (strcmp(keep, "kept")) { printf("FAIL round %d: the kept page changed\n", r); fails++; break; }
		munmap(m, BIG);
	}
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
