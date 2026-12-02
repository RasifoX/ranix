// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* msync as Linux's: MS_INVALIDATE on a locked mapping is EBUSY (its pages may
 * not be dropped: LTP msync03; Ranix said 0), MS_SYNC there is fine; a range
 * with a gap is ENOMEM, and so is one that wraps; a huge length is answered at
 * once (it was walked a page at a time). A file mapping is locked by
 * MAP_LOCKED and after mlockall(MCL_FUTURE): Ranix locked anonymous memory
 * only. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static long long now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000LL + t.tv_nsec / 1000000; }

int main(void)
{
	long pg = sysconf(_SC_PAGESIZE);
	char path[] = "/tmp/msynclock.XXXXXX";
	int fd = mkstemp(path);
	if (fd < 0 || ftruncate(fd, 4 * pg)) FAIL("file");
	unlink(path);
	char *a = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_LOCKED, fd, 0);
	if (a == MAP_FAILED) FAIL("MAP_LOCKED mapping: errno %d", errno);
	errno = 0;
	if (msync(a, pg, MS_INVALIDATE) != -1 || errno != EBUSY) FAIL("MS_INVALIDATE on a locked mapping: errno %d, want EBUSY", errno);
	if (msync(a, pg, MS_SYNC)) FAIL("MS_SYNC on a locked mapping: errno %d", errno);
	munmap(a, pg);
	if (mlockall(MCL_FUTURE)) FAIL("mlockall(MCL_FUTURE): errno %d", errno);
	a = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	errno = 0;
	int lr = a == MAP_FAILED ? -2 : msync(a, pg, MS_INVALIDATE), le = errno;
	munlockall();
	if (lr != -1 || le != EBUSY) FAIL("a file mapping after mlockall(MCL_FUTURE): %d errno %d, want EBUSY", lr, le);
	munmap(a, pg);
	/* two pages mapped, the middle one of three not */
	char *b = mmap(NULL, 3 * pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (b == MAP_FAILED) FAIL("mapping");
	if (msync(b, 3 * pg, MS_SYNC | MS_INVALIDATE)) FAIL("MS_INVALIDATE on an unlocked mapping: errno %d", errno);
	munmap(b + pg, pg);
	errno = 0;
	if (msync(b, 3 * pg, MS_SYNC) != -1 || errno != ENOMEM) FAIL("a range with a gap: errno %d, want ENOMEM", errno);
	long long t0 = now_ms();
	errno = 0;
	if (msync(b, 1UL << 46, MS_SYNC) != -1 || errno != ENOMEM) FAIL("a huge range: errno %d, want ENOMEM", errno);
	if (now_ms() - t0 > 1000) FAIL("a huge range took %lld ms", now_ms() - t0);
	errno = 0;
	if (msync(b + 2 * pg, (size_t)-(long)pg * 2, MS_SYNC) != -1 || errno != ENOMEM) FAIL("a range that wraps: errno %d, want ENOMEM", errno);
	munmap(b, pg);
	munmap(b + 2 * pg, pg);
	close(fd);
	puts("OK");
	return 0;
}
