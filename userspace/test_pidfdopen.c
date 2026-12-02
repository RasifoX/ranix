// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* pidfd_open and waitid(P_PIDFD), as Linux: the fd is close-on-exec, and
 * O_NONBLOCK with PIDFD_NONBLOCK; waitid on a nonblocking pidfd of a live
 * child is EAGAIN, on any pidfd of an exited child it reaps that child; a fd
 * that is no pidfd, or no fd, is EBADF. Ranix left the fd inheritable,
 * ignored PIDFD_NONBLOCK and had no P_PIDFD (LTP pidfd_open01, 04). OK. */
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
#define P_PIDFD_ 3

int main(void)
{
	int p[2];
	if (pipe(p)) FAIL("pipe");
	pid_t c = fork();
	if (c == 0) { char b; (void)!read(p[0], &b, 1); _exit(7); }
	int fd = (int)syscall(SYS_pidfd_open, c, 0);
	int nb = (int)syscall(SYS_pidfd_open, c, O_NONBLOCK);   /* PIDFD_NONBLOCK */
	if (fd < 0 || nb < 0) FAIL("pidfd_open: errno %d", errno);
	if (!(fcntl(fd, F_GETFD) & FD_CLOEXEC)) FAIL("not close-on-exec");
	if (fcntl(fd, F_GETFL) & O_NONBLOCK) FAIL("plain pidfd is nonblocking");
	if (!(fcntl(nb, F_GETFL) & O_NONBLOCK)) FAIL("PIDFD_NONBLOCK not set");
	siginfo_t si;
	memset(&si, 0, sizeof si);
	if (syscall(SYS_waitid, P_PIDFD_, nb, &si, WEXITED, NULL) != -1 || errno != EAGAIN) FAIL("live child, nonblocking: errno %d", errno);
	if (syscall(SYS_waitid, P_PIDFD_, p[0], &si, WEXITED, NULL) != -1 || errno != EBADF) FAIL("not a pidfd: errno %d", errno);
	if (syscall(SYS_waitid, P_PIDFD_, 999, &si, WEXITED, NULL) != -1 || errno != EBADF) FAIL("bad fd: errno %d", errno);
	if (write(p[1], "x", 1) != 1) FAIL("write");
	memset(&si, 0, sizeof si);
	if (syscall(SYS_waitid, P_PIDFD_, fd, &si, WEXITED, NULL)) FAIL("waitid: errno %d", errno);
	if (si.si_pid != c || si.si_code != CLD_EXITED || si.si_status != 7) FAIL("reaped pid %d code %d status %d", si.si_pid, si.si_code, si.si_status);
	if (waitpid(c, NULL, WNOHANG) != -1 || errno != ECHILD) FAIL("the child was not reaped");
	puts("OK");
	return 0;
}
