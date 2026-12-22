// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* madvise checks each mapping it covers, as Linux: DONTNEED on a locked range
 * is EINVAL (DONTNEED_LOCKED is the way), FREE takes private anonymous memory
 * only, MERGEABLE is EINVAL without KSM, a hole in the range is ENOMEM;
 * MADV_REMOVE punches a shared writable memfd mapping (the file reads zeros
 * after), is EINVAL for private anonymous memory and EACCES for a private
 * file mapping. Ranix dropped locked pages, took FREE on a file and ignored
 * REMOVE (LTP madvise02). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)
#ifndef MADV_DONTNEED_LOCKED
#define MADV_DONTNEED_LOCKED 24
#endif

int main(void)
{
	long pg = 4096;
	char *a = mmap(NULL, 4 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (a == MAP_FAILED) FAIL("mmap");
	memset(a, 'x', 4 * pg);
	if (mlock(a, pg)) FAIL("mlock: errno %d", errno);
	if (madvise(a, pg, MADV_DONTNEED) != -1 || errno != EINVAL) FAIL("DONTNEED locked: errno %d", errno);
	if (a[0] != 'x') FAIL("a locked page was dropped");
	if (madvise(a, pg, MADV_DONTNEED_LOCKED)) FAIL("DONTNEED_LOCKED: errno %d", errno);
	munlock(a, pg);
	if (madvise(a + pg, pg, MADV_FREE)) FAIL("FREE anon: errno %d", errno);
	if (madvise(a, pg, MADV_MERGEABLE) != -1 || errno != EINVAL) FAIL("MERGEABLE: errno %d", errno);
	if (madvise(a, pg, MADV_REMOVE) != -1 || errno != EINVAL) FAIL("REMOVE private anon: errno %d", errno);
	munmap(a + 2 * pg, pg);
	if (madvise(a, 4 * pg, MADV_NORMAL) != -1 || errno != ENOMEM) FAIL("hole: errno %d", errno);
	/* the mapped parts are advised all the same */
	a[pg] = a[3 * pg] = 'z';
	if (madvise(a, 4 * pg, MADV_DONTNEED) != -1 || errno != ENOMEM) FAIL("DONTNEED over a hole: errno %d", errno);
	if (a[pg] || a[3 * pg]) FAIL("DONTNEED over a hole left a mapped page: %d %d", a[pg], a[3 * pg]);
	/* a mapping that cannot take the advice comes before the hole (LTP madvise02) */
	char *an = mmap(NULL, 3 * pg, PROT_READ, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (an == MAP_FAILED || munmap(an + pg, pg)) FAIL("shared anon");
	if (madvise(an, 2 * pg, MADV_WIPEONFORK) != -1 || errno != EINVAL) FAIL("WIPEONFORK shared: errno %d, want EINVAL", errno);
	if (madvise(an + pg, 2 * pg, MADV_WIPEONFORK) != -1 || errno != EINVAL) FAIL("WIPEONFORK, a hole then shared: errno %d, want EINVAL", errno);

	int fd = (int)syscall(SYS_memfd_create, "madv", 0);
	char buf[8192];
	memset(buf, 'y', sizeof buf);
	if (fd < 0 || write(fd, buf, sizeof buf) != (ssize_t)sizeof buf) FAIL("memfd");
	char *priv = mmap(NULL, 2 * pg, PROT_READ, MAP_PRIVATE, fd, 0);
	char *sh = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (priv == MAP_FAILED || sh == MAP_FAILED) FAIL("file maps");
	(void)priv[0];
	if (madvise(priv, pg, MADV_FREE) != -1 || errno != EINVAL) FAIL("FREE file: errno %d", errno);
	if (madvise(priv, pg, MADV_REMOVE) != -1 || errno != EACCES) FAIL("REMOVE private file: errno %d", errno);
	if (madvise(sh, pg, MADV_REMOVE)) FAIL("REMOVE shared memfd: errno %d", errno);
	char got[2];
	if (pread(fd, got, 1, 0) != 1 || got[0] != 0 || sh[0] != 0) FAIL("not punched: %d %d", got[0], sh[0]);
	if (pread(fd, got, 1, pg) != 1 || got[0] != 'y') FAIL("punched too far");
	/* REMOVE goes on past a hole */
	if (pwrite(fd, buf, sizeof buf, 0) != (ssize_t)sizeof buf || ftruncate(fd, 3 * pg)) FAIL("refill");
	char *sh3 = mmap(NULL, 3 * pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (sh3 == MAP_FAILED) FAIL("map");
	sh3[2 * pg] = 'w';
	munmap(sh3 + pg, pg);
	if (madvise(sh3, 3 * pg, MADV_REMOVE) != -1 || errno != ENOMEM) FAIL("REMOVE over a hole: errno %d", errno);
	if (sh3[0] || sh3[2 * pg]) FAIL("REMOVE over a hole: %d %d left", sh3[0], sh3[2 * pg]);
	if (pread(fd, got, 1, pg) != 1 || got[0] != 'y') FAIL("REMOVE punched the hole's page");
	puts("OK");
	return 0;
}
