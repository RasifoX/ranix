// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* preadv2(RWF_NOWAIT) reads only what is in memory already: a cache-cold
 * file says EAGAIN, a partly warm one gives the warm part (a short read), a
 * warm one all of it, and a read at the end 0. A pipe is not limited. As
 * Linux's IOCB_NOWAIT buffered read (LTP preadv203); Ranix took the flag as a
 * hint and waited for the disk. argv[1]: a directory on a disk filesystem.
 * The cold part drops the caches: on Ranix as root only (never on a live
 * Linux box). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)
#define SZ (1024 * 1024)   /* well past one readahead transfer (128 KB) */

static long pr2(int fd, void *b, size_t n, off_t off)
{
	struct iovec v = { b, n };
	return syscall(SYS_preadv2, fd, &v, 1, (long)off, (long)((unsigned long long)off >> 32), 0x08 /* RWF_NOWAIT */);
}

static char buf[SZ];

static int cold(int fd)
{
	int d = open("/proc/sys/vm/drop_caches", O_WRONLY);
	if (d < 0 || write(d, "3", 1) != 1) FAIL("drop_caches");
	close(d);
	long r = pr2(fd, buf, SZ, 0);
	if (r != -1 || errno != EAGAIN) FAIL("cold read: %ld errno %d, want EAGAIN", r, errno);
	if (pread(fd, buf, 8192, 0) != 8192) FAIL("warming read");
	r = pr2(fd, buf, SZ, 0);
	if (r < 8192 || r >= SZ) FAIL("partly warm read: %ld, want short >= 8192", r);
	if (buf[0] != 'a' || buf[8191] != 'a') FAIL("short read data");
	return 0;
}

int main(int argc, char **argv)
{
	char path[256];
	snprintf(path, sizeof path, "%s/rwfnowait.%d", argc > 1 ? argv[1] : "/tmp", getpid());
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) FAIL("open %s", path);
	unlink(path);
	memset(buf, 'a', SZ);
	if (write(fd, buf, SZ) != SZ || fsync(fd)) FAIL("write");
	struct utsname u;
	if (geteuid() == 0 && uname(&u) == 0 && strstr(u.release, "ranix") && cold(fd)) return 1;
	if (pread(fd, buf, SZ, 0) != SZ) FAIL("pread");
	long r = pr2(fd, buf, SZ, 0);
	if (r != SZ) FAIL("warm read: %ld errno %d", r, r < 0 ? errno : 0);
	if ((r = pr2(fd, buf, 100, SZ)) != 0) FAIL("read at end: %ld", r);
	/* tmpfs does not say what is in memory: refused, for a read and a write */
	int m = (int)syscall(SYS_memfd_create, "rwf", 0);
	if (m < 0 || write(m, "abc", 3) != 3) FAIL("memfd");
	if ((r = pr2(m, buf, 3, 0)) != -1 || errno != EOPNOTSUPP) FAIL("tmpfs read: %ld errno %d, want EOPNOTSUPP", r, r < 0 ? errno : 0);
	struct iovec wv = { buf, 3 };
	if ((r = syscall(SYS_pwritev2, m, &wv, 1, 0L, 0L, 0x08)) != -1 || errno != EOPNOTSUPP) FAIL("tmpfs write: %ld errno %d, want EOPNOTSUPP", r, r < 0 ? errno : 0);
	int p[2];
	if (pipe(p)) FAIL("pipe");
	if (write(p[1], "xyz", 3) != 3) FAIL("pipe write");
	r = pr2(p[0], buf, 10, -1);
	if (r != 3) FAIL("pipe read: %ld errno %d", r, r < 0 ? errno : 0);
	puts("OK");
	return 0;
}
