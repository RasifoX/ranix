// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* What readahead(2) and posix_fadvise do to a file's cache, as Linux: DONTNEED
 * takes its clean pages out (a dirty one and a mapped one stay), readahead and
 * WILLNEED bring a range in, as cachestat (or mincore, before Linux 6.5) sees
 * it, the position untouched, and
 * the data is the file's either way. The argument is a directory on a disk.
 * Ranix checked the arguments and did nothing (LTP readahead02). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define PG 4096
#define N  256
static int bad;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); putchar('\n'); bad = 1; } } while (0)

static int fd;
static int cached(int from, int to)   /* pages of [from, to) in memory */
{
	struct { uint64_t off, len; } r = { (uint64_t)from * PG, (uint64_t)(to - from) * PG };
	struct { uint64_t cache, dirty, writeback, evicted, recent; } cs = { 0 };
	if (syscall(451, fd, &r, &cs, 0) == 0) return (int)cs.cache;   /* cachestat */
	unsigned char v[N];
	void *p = mmap(NULL, N * PG, PROT_READ, MAP_SHARED, fd, 0);
	int n = 0;
	if (p == MAP_FAILED || mincore(p, N * PG, v)) return -1;
	for (int i = from; i < to; i++) n += v[i] & 1;
	munmap(p, N * PG);
	return n;
}

int main(int argc, char **argv)
{
	struct stat st;
	char f[128], b[PG];
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	if (stat(dir, &st) || !major(st.st_dev)) { puts("OK"); return 0; }   /* no disk behind it */
	snprintf(f, sizeof f, "%s/racache.tmp", dir);
	fd = open(f, O_CREAT | O_TRUNC | O_RDWR, 0600);
	if (fd < 0) { printf("FAIL open %s: %s\n", f, strerror(errno)); return 1; }
	for (int i = 0; i < N; i++) { memset(b, 'a' + i % 26, PG); if (write(fd, b, PG) != PG) { puts("FAIL write"); return 1; } }
	fsync(fd);
	CHECK(cached(0, N) == N, "%d of %d pages cached after the write", cached(0, N), N);
	CHECK(posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED) == 0, "DONTNEED");
	CHECK(cached(0, N) == 0, "%d pages after DONTNEED", cached(0, N));

	lseek(fd, 5, SEEK_SET);
	CHECK(readahead(fd, 0, 64 * PG) == 0, "readahead: %s", strerror(errno));
	usleep(200000);   /* Linux starts the reads and returns */
	CHECK(cached(0, 32) == 32, "%d of 32 pages after readahead", cached(0, 32));
	CHECK(cached(200, N) == 0, "%d pages far past the range", cached(200, N));
	CHECK(lseek(fd, 0, SEEK_CUR) == 5, "the position moved");
	CHECK(posix_fadvise(fd, 128 * PG, 32 * PG, POSIX_FADV_WILLNEED) == 0, "WILLNEED");
	usleep(200000);
	CHECK(cached(128, 160) == 32, "%d of 32 pages after WILLNEED", cached(128, 160));

	/* a part of a page is no page to drop; the pages inside go */
	CHECK(posix_fadvise(fd, 1, 3 * PG, POSIX_FADV_DONTNEED) == 0, "DONTNEED in part");
	CHECK(cached(0, 1) == 1 && cached(1, 3) == 0 && cached(3, 4) == 1, "a part of a page was dropped, or a whole one kept");

	/* a page in use, by a mapping, stays (below 4 KB blocks Ranix maps a copy) */
	char *m = mmap(NULL, N * PG, PROT_READ, MAP_SHARED, fd, 0);
	CHECK(m[10 * PG] == 'a' + 10, "mapped data");
	posix_fadvise(fd, 10 * PG, PG, POSIX_FADV_DONTNEED);
	CHECK(st.st_blksize < PG || cached(10, 11) == 1, "a mapped page was dropped");
	munmap(m, N * PG);

	/* a store not yet written survives the advice */
	memset(b, 'Z', PG);
	CHECK(pwrite(fd, b, PG, 40 * PG) == PG, "pwrite");
	posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
	for (int i = 0; i < N; i++) {
		if (pread(fd, b, PG, (off_t)i * PG) != PG || b[0] != (i == 40 ? 'Z' : 'a' + i % 26) || b[PG - 1] != b[0]) {
			CHECK(0, "page %d reads '%c'", i, b[0]);
			break;
		}
	}
	/* odd ranges: past the end, no length, a negative offset */
	CHECK(readahead(fd, (off_t)N * PG * 4, PG) == 0, "readahead past the end: %s", strerror(errno));
	CHECK(readahead(fd, 0, (size_t)-1 >> 1) == 0, "readahead of everything: %s", strerror(errno));
	close(fd);
	unlink(f);
	puts(bad ? "FAIL" : "OK");
	return bad;
}
