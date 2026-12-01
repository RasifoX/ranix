// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* Every call that takes a signal mask takes exactly the kernel's sigset_t
 * size (8 bytes here), as Linux: rt_sigaction, rt_sigsuspend, ppoll, pselect6
 * and epoll_pwait refuse any other with EINVAL; with no mask the size is not
 * looked at. Ranix took a size of -1 in rt_sigaction (LTP rt_sigaction03: 150
 * failures) and never looked in the others. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/syscall.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

struct ksa { void *handler; unsigned long flags; void *restorer; uint64_t mask; };

int main(void)
{
	struct ksa sa, old;
	memset(&sa, 0, sizeof sa);
	sa.handler = SIG_IGN;
	if (syscall(SYS_rt_sigaction, SIGUSR1, &sa, &old, (size_t)-1) != -1 || errno != EINVAL) FAIL("rt_sigaction size -1: errno %d", errno);
	if (syscall(SYS_rt_sigaction, SIGUSR1, &sa, &old, 16) != -1 || errno != EINVAL) FAIL("rt_sigaction size 16: errno %d", errno);
	if (syscall(SYS_rt_sigaction, SIGUSR1, &sa, &old, 8)) FAIL("rt_sigaction size 8: errno %d", errno);
	uint64_t m = 0;
	if (syscall(SYS_rt_sigsuspend, &m, 4) != -1 || errno != EINVAL) FAIL("rt_sigsuspend size 4: errno %d", errno);
	struct timespec z = { 0, 0 };
	if (syscall(SYS_ppoll, NULL, 0, &z, &m, 4) != -1 || errno != EINVAL) FAIL("ppoll size 4: errno %d", errno);
	if (syscall(SYS_ppoll, NULL, 0, &z, NULL, 4) != 0) FAIL("ppoll no mask: errno %d", errno);
	if (syscall(SYS_ppoll, NULL, 0, &z, &m, 8) != 0) FAIL("ppoll size 8: errno %d", errno);
	struct { const void *set; size_t len; } ps = { &m, 4 };
	if (syscall(SYS_pselect6, 0, NULL, NULL, NULL, &z, &ps) != -1 || errno != EINVAL) FAIL("pselect6 size 4: errno %d", errno);
	ps.len = 8;
	if (syscall(SYS_pselect6, 0, NULL, NULL, NULL, &z, &ps) != 0) FAIL("pselect6 size 8: errno %d", errno);
	int ep = epoll_create1(0);
	struct epoll_event ev;
	if (syscall(SYS_epoll_pwait, ep, &ev, 1, 0, &m, 4) != -1 || errno != EINVAL) FAIL("epoll_pwait size 4: errno %d", errno);
	if (syscall(SYS_epoll_pwait, ep, &ev, 1, 0, &m, 8) != 0) FAIL("epoll_pwait size 8: errno %d", errno);
	puts("OK");
	return 0;
}
