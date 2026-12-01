// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* tee(2) and vmsplice(2), as Linux: vmsplice puts the caller's memory into a
 * pipe and takes it out of one; tee copies a pipe's bytes into another and
 * leaves them; a full pipe with SPLICE_F_NONBLOCK is EAGAIN; a file, the same
 * pipe twice, or too many segments are refused. Ranix had neither (ENOSYS:
 * LTP tee01-02, vmsplice01-04). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

int main(void)
{
	int a[2], b[2];
	if (pipe(a) || pipe(b)) FAIL("pipe");
	char m1[] = "hello ", m2[] = "world";
	struct iovec iv[2] = { { m1, 6 }, { m2, 5 } };
	long r = vmsplice(a[1], iv, 2, 0);
	if (r != 11) FAIL("vmsplice into the pipe: %ld errno %d", r, errno);
	r = tee(a[0], b[1], 64, 0);
	if (r != 11) FAIL("tee: %ld errno %d", r, errno);
	char x[32] = { 0 }, y[32] = { 0 };
	struct iovec out = { x, sizeof x };
	r = vmsplice(a[0], &out, 1, 0);   /* the read end: out to memory */
	if (r != 11 || memcmp(x, "hello world", 11)) FAIL("vmsplice out of the pipe: %ld '%s'", r, x);
	if (read(b[0], y, sizeof y) != 11 || memcmp(y, "hello world", 11)) FAIL("tee'd bytes: '%s'", y);
	/* tee leaves the bytes, and finds none with no writer left */
	if (vmsplice(a[1], iv, 1, 0) != 6 || tee(a[0], b[1], 3, 0) != 3 || read(a[0], x, 32) != 6)
		FAIL("tee did not leave the bytes in the first pipe");
	if (read(b[0], y, 32) != 3) FAIL("tee of 3 bytes");
	int fd = open("/dev/null", O_RDWR);
	if (tee(fd, b[1], 1, 0) != -1 || errno != EINVAL) FAIL("tee from a file: errno %d", errno);
	if (tee(a[0], a[1], 1, 0) != -1 || errno != EINVAL) FAIL("tee to the same pipe: errno %d", errno);
	if (vmsplice(fd, iv, 1, 0) != -1 || errno != EBADF) FAIL("vmsplice to a file: errno %d", errno);
	if (vmsplice(a[1], iv, IOV_MAX + 1, 0) != -1 || errno != EINVAL) FAIL("vmsplice past IOV_MAX: errno %d", errno);
	if (tee(a[0], b[1], 1, SPLICE_F_NONBLOCK) != -1 || errno != EAGAIN) FAIL("tee from an empty pipe, NONBLOCK: errno %d", errno);
	/* a vmsplice bigger than the pipe puts in what fits and returns, as
	 * Linux (Ranix waited for room for all of it: LTP vmsplice01 hung) */
	{
		static char huge[256 * 1024];
		int c[2];
		if (pipe(c)) FAIL("pipe");
		long put = vmsplice(c[1], &(struct iovec){ huge, sizeof huge }, 1, 0);
		if (put <= 0 || put >= (long)sizeof huge) FAIL("vmsplice of 256 KB into an empty pipe: %ld", put);
		close(c[0]); close(c[1]);
	}
	{   /* splice into an O_APPEND file is EINVAL, as Linux */
		int c[2], af = open("/tmp/rx-splice-append", O_CREAT | O_WRONLY | O_APPEND, 0600);
		if (af < 0 || pipe(c) || write(c[1], "abc", 3) != 3) FAIL("setup for the O_APPEND splice");
		long sr = splice(c[0], NULL, af, NULL, 3, 0);
		int se = errno;
		close(af); close(c[0]); close(c[1]); unlink("/tmp/rx-splice-append");
		if (sr != -1 || se != EINVAL) FAIL("splice into an O_APPEND file: %ld errno %d, want EINVAL", sr, se);
	}
	static char big[4096];
	while (vmsplice(a[1], &(struct iovec){ big, sizeof big }, 1, SPLICE_F_NONBLOCK) > 0)
		;
	if (errno != EAGAIN) FAIL("vmsplice to a full pipe, NONBLOCK: errno %d", errno);
	puts("OK");
	return 0;
}
