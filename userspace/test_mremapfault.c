// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* mremap of an address with nothing mapped is EFAULT, as Linux, whether it may
 * move, must stay, or goes to a fixed place, and so is an old size running past
 * the mapping; Ranix said EINVAL on the moving paths (LTP mremap03: one
 * PROT_NONE page and an old size of several, a regression of c1186). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <sys/mman.h>

int main(void)
{
	char *gone = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	char *to = mmap(NULL, 16384, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	munmap(gone, 8192);
	struct { int flags; const char *what; } c[3] = { { MREMAP_MAYMOVE, "MAYMOVE" }, { 0, "in place" },
	                                                 { MREMAP_MAYMOVE | MREMAP_FIXED, "FIXED" } };
	for (int i = 0; i < 3; i++) {
		void *r = mremap(gone, 4096, 8192, c[i].flags, to);
		if (r != MAP_FAILED || errno != EFAULT) { printf("FAIL %s: errno %d, want EFAULT\n", c[i].what, errno); return 1; }
	}
	char *one = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (mremap(one, 16384, 32768, MREMAP_MAYMOVE) != MAP_FAILED || errno != EFAULT) {
		printf("FAIL old size past a one-page mapping: errno %d, want EFAULT\n", errno);
		return 1;
	}
	/* a range over two touching mappings (a grow in place) is fine */
	char *two = mmap(NULL, 2 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	munmap(two + 4096, 4096);
	if (mremap(two, 4096, 2 * 4096, 0) != two || mremap(two, 2 * 4096, 4096, 0) != two) {
		printf("FAIL shrinking over two touching mappings: errno %d\n", errno);
		return 1;
	}
	puts("OK");
	return 0;
}
