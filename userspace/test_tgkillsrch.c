// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* tgkill and tkill as Linux. RLIMIT_SIGPENDING caps queued real-time signals:
 * with it at 8, eight queue and the ninth is EAGAIN (Ranix ignored the limit,
 * LTP tgkill02). A thread that has exited is no target: tgkill and tkill on its
 * tid give ESRCH, though its slot may wait to be reaped (LTP tgkill03). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static volatile long gone_tid;
static void *quit(void *a) { gone_tid = syscall(SYS_gettid); return a; }

int main(void)
{
	pid_t pid = getpid();
	long me = syscall(SYS_gettid);
	sigset_t set;
	sigemptyset(&set);
	sigaddset(&set, SIGRTMIN);
	sigprocmask(SIG_BLOCK, &set, NULL);
	struct rlimit rl = { 8, 8 };
	if (setrlimit(RLIMIT_SIGPENDING, &rl)) FAIL("setrlimit: %m");
	for (int i = 0; i < 8; i++)
		if (syscall(SYS_tgkill, pid, me, SIGRTMIN)) FAIL("queued signal %d of 8: errno %d", i + 1, errno);
	errno = 0;
	if (syscall(SYS_tgkill, pid, me, SIGRTMIN) != -1 || errno != EAGAIN)
		FAIL("a ninth with RLIMIT_SIGPENDING 8: errno %d, want EAGAIN", errno);
	siginfo_t si;
	struct timespec z = { 0, 0 };
	int n = 0;
	while (sigtimedwait(&set, &si, &z) == SIGRTMIN) n++;
	if (n != 8) FAIL("took %d queued signals, want 8", n);

	pthread_t t;
	if (pthread_create(&t, NULL, quit, NULL)) FAIL("pthread_create");
	pthread_detach(t);
	while (!gone_tid) usleep(1000);
	usleep(200000);   /* it has returned and exited */
	errno = 0;
	if (syscall(SYS_tgkill, pid, gone_tid, SIGUSR1) != -1 || errno != ESRCH)
		FAIL("tgkill on an exited thread: errno %d, want ESRCH", errno);
	errno = 0;
	if (syscall(SYS_tkill, gone_tid, SIGUSR1) != -1 || errno != ESRCH)
		FAIL("tkill on an exited thread: errno %d, want ESRCH", errno);
	puts("OK");
	return 0;
}
