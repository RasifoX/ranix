// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* pidfd_send_signal with a siginfo, as Linux: si_signo other than the signal
 * is EINVAL, a siginfo that looks like the kernel's (si_code >= 0) to another
 * process is EPERM, and a SI_QUEUE one arrives with its code and value; no
 * siginfo is a kill(2). Ranix ignored the siginfo and sent the signal (LTP
 * pidfd_send_signal02). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

int main(void)
{
	sigset_t s;
	sigemptyset(&s);
	sigaddset(&s, SIGUSR1);
	sigprocmask(SIG_BLOCK, &s, NULL);   /* the child inherits it blocked */
	pid_t c = fork();
	if (c == 0) {
		siginfo_t si;
		int r = sigwaitinfo(&s, &si);
		_exit(r == SIGUSR1 && si.si_code == SI_QUEUE && si.si_value.sival_int == 42 ? 0 : 1);
	}
	int pfd = (int)syscall(SYS_pidfd_open, c, 0);
	if (pfd < 0) FAIL("pidfd_open: errno %d", errno);
	siginfo_t info;
	memset(&info, 0, sizeof info);
	info.si_signo = SIGUSR1;
	info.si_code = SI_QUEUE;
	info.si_pid = getpid();
	info.si_uid = getuid();
	info.si_value.sival_int = 42;
	if (syscall(SYS_pidfd_send_signal, pfd, SIGUSR2, &info, 0) != -1 || errno != EINVAL) FAIL("si_signo mismatch: errno %d", errno);
	info.si_code = 0x80;   /* SI_KERNEL */
	if (syscall(SYS_pidfd_send_signal, pfd, SIGUSR1, &info, 0) != -1 || errno != EPERM) FAIL("forged si_code: errno %d", errno);
	info.si_code = SI_QUEUE;
	if (syscall(SYS_pidfd_send_signal, pfd, SIGUSR1, &info, 0)) FAIL("SI_QUEUE: errno %d", errno);
	int st;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) FAIL("the child got another siginfo: status %x", st);
	if (syscall(SYS_pidfd_send_signal, pfd, 0, NULL, 0) != -1 || errno != ESRCH) FAIL("reaped child: errno %d", errno);
	puts("OK");
	return 0;
}
