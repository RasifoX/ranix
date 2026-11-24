// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A /proc file longer than a page is read whole. Every /proc file was rendered
 * into one 4 KB page and cut there without a word: python3's maps on Casper
 * ended at exactly 4096 bytes, 97 lines of its real ~150. Maps 400 separate
 * regions, then reads /proc/self/maps in small and large reads: every region
 * is listed, both reads agree, the file ends with a newline. OK. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define REGIONS 400

/* into a buffer allocated beforehand: a malloc between the two reads would
 * itself add a mapping */
static char *slurp(char *b, size_t chunk, size_t *len)
{
	int fd = open("/proc/self/maps", O_RDONLY);
	if (fd < 0) return 0;
	size_t cap = 1 << 20, n = 0;
	ssize_t r;
	while (b && n < cap && (r = read(fd, b + n, chunk < cap - n ? chunk : cap - n)) > 0) n += (size_t)r;
	close(fd);
	*len = n;
	return b;
}

int main(void)
{
	long pg = sysconf(_SC_PAGESIZE);
	/* one reservation, every other page mapped with its own protection so the
	 * neighbours cannot merge into one region */
	char *base = mmap(0, (size_t)pg * REGIONS * 2, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (base == MAP_FAILED) { puts("FAIL mmap"); return 1; }
	for (int i = 0; i < REGIONS; i++)
		if (mprotect(base + (size_t)pg * 2 * i, (size_t)pg, PROT_READ)) { puts("FAIL mprotect"); return 1; }

	size_t la, lb;
	char *ba = malloc(1 << 20), *bb = malloc(1 << 20);
	if (!ba || !bb) { puts("FAIL malloc"); return 1; }
	char *a = slurp(ba, 1 << 16, &la), *b = slurp(bb, 100, &lb);
	if (!a || !b) { puts("FAIL read /proc/self/maps"); return 1; }
	if (la != lb || memcmp(a, b, la)) { printf("FAIL big and small reads differ: %zu vs %zu bytes\n", la, lb); return 1; }
	if (!la || a[la - 1] != '\n') { printf("FAIL maps (%zu bytes) does not end in a newline\n", la); return 1; }

	char want[32];
	int found = 0;
	for (int i = 0; i < REGIONS; i++) {
		snprintf(want, sizeof want, "%lx-", (unsigned long)(base + (size_t)pg * 2 * i));
		for (char *p = a; p && p < a + la; p = memchr(p, '\n', (size_t)(a + la - p)), p = p ? p + 1 : 0)
			if (!strncmp(p, want, strlen(want))) { found++; break; }
	}
	if (found != REGIONS) { printf("FAIL maps lists %d of %d regions (%zu bytes)\n", found, REGIONS, la); return 1; }
	puts("OK");
	return 0;
}
