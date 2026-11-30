// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* signalfd on an existing signalfd changes its mask and returns that fd, as
 * Linux; the flags it was made with stay (a blocking one stays blocking). An
 * fd that is not a signalfd is EINVAL, a closed one EBADF. Ranix returned 0
 * and took the new flags (LTP signalfd01), and said EBADF for any other fd
 * (signalfd02). OK. */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <sys/signalfd.h>
#include <unistd.h>

int main(void)
{
	sigset_t m1, m2;
	sigemptyset(&m1); sigaddset(&m1, SIGUSR1);
	sigemptyset(&m2); sigaddset(&m2, SIGUSR2);
	sigset_t both = m1;
	sigaddset(&both, SIGUSR2);
	sigprocmask(SIG_BLOCK, &both, NULL);
	int fd = signalfd(-1, &m1, 0);
	if (fd < 0) { puts("FAIL signalfd"); return 1; }
	int r = signalfd(fd, &m2, SFD_NONBLOCK);
	if (r != fd) { printf("FAIL update returned %d, want the fd %d\n", r, fd); return 1; }
	if (fcntl(fd, F_GETFL) & O_NONBLOCK) { puts("FAIL update changed the fd's flags"); return 1; }
	kill(getpid(), SIGUSR2);
	struct signalfd_siginfo si;
	if (read(fd, &si, sizeof si) != sizeof si || si.ssi_signo != SIGUSR2) { puts("FAIL the new mask is not read"); return 1; }
	int p[2];
	if (pipe(p)) return 1;
	if (signalfd(p[0], &m1, 0) != -1 || errno != EINVAL) { printf("FAIL a pipe as signalfd: errno %d, want EINVAL\n", errno); return 1; }
	close(p[0]);
	if (signalfd(p[0], &m1, 0) != -1 || errno != EBADF) { printf("FAIL a closed fd: errno %d, want EBADF\n", errno); return 1; }
	puts("OK");
	return 0;
}
