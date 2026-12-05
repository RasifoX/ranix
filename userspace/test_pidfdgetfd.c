// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* pidfd_getfd, as Linux: a copy of an fd of another process, close-on-exec;
 * flags must be 0 (EINVAL), a closed targetfd or a non-pidfd is EBADF, a
 * process that is gone is ESRCH. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

#ifdef __mips__
#define NR_PIDFD_GETFD 4438
#define NR_PIDFD_OPEN  4434
#else
#define NR_PIDFD_GETFD 438
#define NR_PIDFD_OPEN  434
#endif

#define TFD 20   /* where the child holds the pipe's read end */

static long getfd(int pidfd, int tfd, unsigned int flags)
{
	return syscall(NR_PIDFD_GETFD, pidfd, tfd, flags);
}

int main(void)
{
	int p[2], hold[2];
	if (pipe(p) || pipe(hold)) FAIL("pipe");
	pid_t c = fork();
	if (c < 0) FAIL("fork");
	if (c == 0) {
		char b;
		close(p[1]);
		if (dup2(p[0], TFD) != TFD) _exit(2);
		close(hold[1]);
		(void)!read(hold[0], &b, 1);   /* wait for the parent */
		_exit(0);
	}
	close(hold[0]);
	close(p[0]);
	int pidfd = (int)syscall(NR_PIDFD_OPEN, c, 0);
	if (pidfd < 0) FAIL("pidfd_open: errno %d", errno);

	/* the child's dup2 may not have run yet */
	int fd = -1;
	for (int i = 0; i < 200; i++) {
		fd = (int)getfd(pidfd, TFD, 0);
		if (fd >= 0 || errno != EBADF) break;
		usleep(10000);
	}
	if (fd < 0) FAIL("pidfd_getfd: errno %d", errno);
	if (!(fcntl(fd, F_GETFD) & FD_CLOEXEC)) FAIL("not close-on-exec");
	/* the write end is ours: what we write comes out of the copy */
	if (write(p[1], "x", 1) != 1) FAIL("write");
	char b = 0;
	if (read(fd, &b, 1) != 1 || b != 'x') FAIL("read through the copy");

	if (getfd(pidfd, TFD, 1) != -1 || errno != EINVAL) FAIL("flags 1: errno %d", errno);
	if (getfd(pidfd, 999, 0) != -1 || errno != EBADF) FAIL("closed targetfd: errno %d", errno);
	if (getfd(fd, TFD, 0) != -1 || errno != EBADF) FAIL("non-pidfd: errno %d", errno);
	if (getfd(-1, TFD, 0) != -1 || errno != EBADF) FAIL("bad pidfd: errno %d", errno);

	close(hold[1]);   /* the child exits */
	int st;
	if (waitpid(c, &st, 0) != c) FAIL("waitpid");
	if (getfd(pidfd, TFD, 0) != -1 || errno != ESRCH) FAIL("gone child: errno %d", errno);
	puts("OK");
	return 0;
}
