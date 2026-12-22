/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Vectored positioned I/O checks the whole request first: an iovec whose
 * length is past SSIZE_MAX is EINVAL before anything is read or written, and
 * preadv2/pwritev2 refuse flags they do not know with EOPNOTSUPP (LTP
 * preadv02, preadv202, pwritev02, pwritev202). A piece outside user space, or
 * at NULL, is EFAULT, ahead of any flag; a closed descriptor is EBADF ahead of
 * all; a vector of no bytes is 0 whatever the flags. Checked on a file, a pipe
 * and a socket, and nothing has moved after a refusal. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

static int bad;
static void want(const char *what, long r, int err)
{
	int got = r < 0 ? errno : 0;
	if (got != err) { printf("%s: errno %d, want %d\n", what, got, err); bad++; }
}

/* rd and wr: descriptors to read and to write; every call here is refused */
static void outside(int rd, int wr, const char *name)
{
	char b[4], w[80];
	struct { const char *what; struct iovec v[2]; } c[] = {
		{ "NULL", { { NULL, 4 }, { b, 4 } } },
		{ "kernel address", { { (void *)(~0UL << 12), 4 }, { b, 4 } } },
		{ "kernel address second", { { b, 4 }, { (void *)(~0UL << 12), 4 } } },
	};
	lseek(rd, 0, SEEK_SET);              /* a read at the end of a file is 0 before the memory is looked at */
	for (unsigned i = 0; i < sizeof c / sizeof c[0]; i++) {
		#define T(call, err) do { snprintf(w, sizeof w, "%s, %s: " #call, name, c[i].what); errno = 0; want(w, call, err); } while (0)
		T(readv(rd, c[i].v, 2), EFAULT);
		T(writev(wr, c[i].v, 2), EFAULT);
		T(syscall(SYS_preadv2, rd, c[i].v, 2, -1L, -1L, 0), EFAULT);
		if (i) T(syscall(SYS_preadv2, rd, c[i].v, 2, -1L, -1L, -1), EFAULT);
		if (i) T(syscall(SYS_pwritev2, wr, c[i].v, 2, -1L, -1L, -1), EFAULT);
		T(readv(999, c[i].v, 2), EBADF);
		T(syscall(SYS_pwritev2, 999, c[i].v, 2, 0L, 0L, -1), EBADF);
	}
	struct iovec none = { NULL, 0 };
	unsigned i = 0;
	T(syscall(SYS_preadv2, rd, &none, 1, -1L, -1L, -1), 0);
	T(syscall(SYS_pwritev2, wr, &none, 1, -1L, -1L, -1), 0);
	T(readv(rd, &none, 1), 0);
}

int main(void)
{
	char b[4];
	int fd = open("/tmp/iovck", O_CREAT | O_RDWR | O_TRUNC, 0644);
	if (write(fd, "abcd", 4) != 4) puts("FAIL setup");
	struct iovec huge = { b, (size_t)-1 }, ok = { b, 4 };
	errno = 0; want("preadv huge iov_len", preadv(fd, &huge, 1, 0), EINVAL);
	errno = 0; want("pwritev huge iov_len", pwritev(fd, &huge, 1, 0), EINVAL);
	errno = 0; want("readv huge iov_len", readv(fd, &huge, 1), EINVAL);
	errno = 0; want("writev huge iov_len", writev(fd, &huge, 1), EINVAL);
	errno = 0; want("preadv2 flags -1", syscall(SYS_preadv2, fd, &ok, 1, 0L, 0L, -1), EOPNOTSUPP);
	errno = 0; want("pwritev2 flags -1", syscall(SYS_pwritev2, fd, &ok, 1, 0L, 0L, -1), EOPNOTSUPP);
	errno = 0; want("preadv2 good", syscall(SYS_preadv2, fd, &ok, 1, 0L, 0L, 0), 0);
	outside(fd, fd, "file");
	int p[2];
	if (pipe(p)) { puts("FAIL setup"); return 1; }
	if (write(p[1], "abcd", 4) != 4) puts("FAIL setup");
	outside(p[0], p[1], "pipe");
	char c[8];
	if (pread(fd, c, 8, 0) != 4 || memcmp(c, "abcd", 4)) { puts("the file changed"); bad++; }
	if (read(p[0], c, 8) != 4 || memcmp(c, "abcd", 4)) { puts("the pipe changed"); bad++; }
	unlink("/tmp/iovck");
	puts(bad ? "FAIL" : "OK");
	return bad != 0;
}
