// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* cachestat(2), Linux 6.5 (451): how many pages of a file range are in the
 * page cache and how many of those are dirty. Linux: len 0 means to the end of
 * the file, a range past the end counts nothing, a pipe has no pages, flags
 * other than 0 are EINVAL, a bad range pointer EFAULT, a bad fd EBADF, and
 * since 6.10 a caller who could not write the file (read-only fd, not the
 * owner, no write permission) gets EPERM. A file in memory (tmpfs) is cached
 * but for its holes; on a disk (DIR, argv[1], when not /tmp) the pages just written are
 * cached and dirty, and none dirty after fsync. Ranix answered ENOSYS. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define NR_CACHESTAT 451
struct range { uint64_t off, len; };
struct cs { uint64_t nr_cache, nr_dirty, nr_writeback, nr_evicted, nr_recently_evicted; };

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static long cstat(int fd, uint64_t off, uint64_t len, struct cs *c)
{
	struct range r = { off, len };
	memset(c, 0xff, sizeof *c);
	return syscall(NR_CACHESTAT, fd, &r, c, 0);
}

static int make(const char *path, int pages)
{
	int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0644);
	if (fd < 0) return -1;
	char page[4096];
	memset(page, 'r', sizeof page);
	for (int i = 0; i < pages; i++)
		if (write(fd, page, sizeof page) != (ssize_t)sizeof page) return -1;
	return fd;
}

/* a file whose pages live in memory: every page of the range is cached */
static int in_memory(void)
{
	int fd = make("/tmp/cachestat.mem", 3);
	if (fd < 0) FAIL("tmp file: %s", strerror(errno));
	struct cs c;
	if (cstat(fd, 0, 0, &c) || c.nr_cache != 3 || c.nr_writeback || c.nr_evicted)
		FAIL("whole tmp file: cache %llu (%s)", (unsigned long long)c.nr_cache, strerror(errno));
	if (cstat(fd, 4096, 4096, &c) || c.nr_cache != 1) FAIL("one page: %llu", (unsigned long long)c.nr_cache);
	if (cstat(fd, 4095, 2, &c) || c.nr_cache != 2) FAIL("two pages across: %llu", (unsigned long long)c.nr_cache);
	if (cstat(fd, 1 << 20, 0, &c) || c.nr_cache != 0) FAIL("past the end: %llu", (unsigned long long)c.nr_cache);
	if (cstat(fd, 4096, ~0ULL, &c) || c.nr_cache != 2) FAIL("to the end, huge len: %llu", (unsigned long long)c.nr_cache);
	/* pages 3 to 5119 a hole, one page written behind it, the size far past that */
	if (pwrite(fd, "x", 1, 5120 * 4096L) != 1 || ftruncate(fd, 1L << 36)) FAIL("growing it: %s", strerror(errno));
	if (cstat(fd, 0, 0, &c) || c.nr_cache != 4) FAIL("with holes: %llu of 4", (unsigned long long)c.nr_cache);
	if (cstat(fd, 3 * 4096, 1000 * 4096, &c) || c.nr_cache != 0) FAIL("in a hole: %llu", (unsigned long long)c.nr_cache);

	struct range r = { 0, 0 };
	if (syscall(NR_CACHESTAT, fd, &r, &c, 1) != -1 || errno != EINVAL) FAIL("flags 1: %s", strerror(errno));
	if (syscall(NR_CACHESTAT, fd, (void *)8, &c, 0) != -1 || errno != EFAULT) FAIL("bad range: %s", strerror(errno));
	if (syscall(NR_CACHESTAT, fd, &r, (void *)8, 0) != -1 || errno != EFAULT) FAIL("bad answer: %s", strerror(errno));
	if (syscall(NR_CACHESTAT, 999, &r, &c, 0) != -1 || errno != EBADF) FAIL("bad fd: %s", strerror(errno));
	close(fd);

	/* a reader who may not write the file learns nothing */
	chmod("/tmp/cachestat.mem", 0644);
	pid_t p = fork();
	if (p == 0) {
		if (setgid(65534) || setuid(65534)) _exit(2);
		int rfd = open("/tmp/cachestat.mem", O_RDONLY);
		_exit(rfd >= 0 && cstat(rfd, 0, 0, &c) == -1 && errno == EPERM ? 0 : 1);
	}
	int st;
	waitpid(p, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) FAIL("read-only stranger: status %x", st);
	unlink("/tmp/cachestat.mem");

	int pp[2];
	if (pipe(pp)) FAIL("pipe");
	if (cstat(pp[0], 0, 0, &c) || c.nr_cache || c.nr_dirty) FAIL("pipe: %s", strerror(errno));
	close(pp[0]); close(pp[1]);
	return 0;
}

/* a disk's file: written pages are cached and dirty until fsync */
static int on_disk(const char *dir)
{
	char path[256];
	snprintf(path, sizeof path, "%s/cachestat.disk", dir);
	int fd = make(path, 4);
	if (fd < 0) FAIL("disk file: %s", strerror(errno));
	struct cs c;
	if (cstat(fd, 0, 0, &c) || c.nr_cache != 4 || c.nr_dirty == 0)
		FAIL("written: cache %llu dirty %llu", (unsigned long long)c.nr_cache, (unsigned long long)c.nr_dirty);
	if (fsync(fd)) FAIL("fsync: %s", strerror(errno));
	if (cstat(fd, 0, 0, &c) || c.nr_cache != 4 || c.nr_dirty != 0)
		FAIL("after fsync: cache %llu dirty %llu", (unsigned long long)c.nr_cache, (unsigned long long)c.nr_dirty);
	close(fd);
	unlink(path);
	return 0;
}

int main(int argc, char **argv)
{
	if (in_memory()) return 1;
	if (argc > 1 && strcmp(argv[1], "/tmp") && on_disk(argv[1])) return 1;
	printf("OK\n");
	return 0;
}
