// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* mremap without MREMAP_MAYMOVE grows a shared file mapping in place when the
 * pages after it are free (Linux vma_expand; LTP mmap16): the new page is the
 * file's next page, writes through it reach the file, and a grow into a page
 * that is mapped is still ENOMEM. Ranix said ENOMEM for every file mapping.
 * argv[1]: a directory on the filesystem to test. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

int main(int argc, char **argv)
{
	long pg = sysconf(_SC_PAGESIZE);
	char p[256];
	snprintf(p, sizeof p, "%s/mremapfile.%d", argc > 1 ? argv[1] : "/tmp", getpid());
	int fd = open(p, O_CREAT | O_TRUNC | O_RDWR, 0644);
	if (fd < 0 || ftruncate(fd, 2 * pg)) { puts("FAIL setup"); return 1; }
	char *res = mmap(NULL, 3 * pg, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	munmap(res, 3 * pg);
	char *a = mmap(res, 1024, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
	if (a == MAP_FAILED) { puts("FAIL mmap"); return 1; }
	pwrite(fd, "second", 6, pg);
	char *b = mremap(a, 1024, 2 * pg, 0);
	CHECK(b == a, "mremap of a file mapping in place: %s", b == MAP_FAILED ? strerror(errno) : "moved");
	if (b == a) {
		CHECK(!memcmp(a + pg, "second", 6), "the grown page is not the file's second page");
		memcpy(a + pg + 100, "through", 7);
		msync(a, 2 * pg, MS_SYNC);
		char got[8] = "";
		pread(fd, got, 7, pg + 100);
		CHECK(!memcmp(got, "through", 7), "a write to the grown page did not reach the file");
		char *blk = mmap(a + 2 * pg, pg, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
		char *c = mremap(a, 2 * pg, 3 * pg, 0);
		CHECK(c == MAP_FAILED && errno == ENOMEM, "a grow into a mapped page: %s", c == MAP_FAILED ? strerror(errno) : "succeeded");
		if (blk != MAP_FAILED) munmap(blk, pg);
	}
	munmap(a, 2 * pg);
	close(fd);
	unlink(p);
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
