/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* SIGCHLD says which child ended and how, as on Linux: si_code CLD_EXITED,
 * CLD_KILLED or CLD_DUMPED, si_pid the child, si_status its exit status or
 * signal; read through signalfd and in an SA_SIGINFO handler. SIGCHLD was a
 * bare bit: signalfd gave si_code 0, status 0 and the reader's own pid, and
 * util-linux script(1), which reaps only on CLD_*, never ended. Prints OK. */
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/signalfd.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile int h_code, h_pid, h_status, h_n;
static void on(int s, siginfo_t *si, void *c)
{
	(void)s; (void)c;
	h_code = si->si_code; h_pid = si->si_pid; h_status = si->si_status; h_n++;
}

static int via_signalfd(int fd, pid_t want, int code, int status, const char *what)
{
	struct pollfd p = { fd, POLLIN, 0 };
	struct signalfd_siginfo si;
	if (poll(&p, 1, 3000) != 1 || read(fd, &si, sizeof si) != sizeof si) { printf("FAIL %s: no SIGCHLD\n", what); return 1; }
	if (si.ssi_code != code || (pid_t)si.ssi_pid != want || si.ssi_status != status) {
		printf("FAIL %s: code %d pid %u status %d, want %d %d %d\n", what, si.ssi_code, si.ssi_pid, si.ssi_status, code, (int)want, status);
		return 1;
	}
	waitpid(want, NULL, 0);
	return 0;
}

int main(void)
{
	sigset_t s; sigemptyset(&s); sigaddset(&s, SIGCHLD);
	sigprocmask(SIG_BLOCK, &s, NULL);
	int fd = signalfd(-1, &s, SFD_CLOEXEC);
	if (fd < 0) { puts("FAIL signalfd"); return 1; }
	pid_t c = fork();
	if (c == 0) _exit(7);
	if (via_signalfd(fd, c, CLD_EXITED, 7, "exit(7)")) return 1;
	c = fork();
	if (c == 0) { pause(); _exit(0); }
	kill(c, SIGKILL);
	if (via_signalfd(fd, c, CLD_KILLED, SIGKILL, "SIGKILL")) return 1;
	close(fd);

	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = on;
	sa.sa_flags = SA_SIGINFO;
	sigaction(SIGCHLD, &sa, NULL);
	c = fork();
	if (c == 0) _exit(42);
	sigprocmask(SIG_UNBLOCK, &s, NULL);
	for (int i = 0; i < 300 && !h_n; i++) usleep(10000);
	waitpid(c, NULL, 0);
	if (!h_n || h_code != CLD_EXITED || h_pid != c || h_status != 42) {
		printf("FAIL SA_SIGINFO: n %d code %d pid %d status %d, want CLD_EXITED %d 42\n", h_n, h_code, h_pid, h_status, (int)c);
		return 1;
	}
	puts("OK");
	return 0;
}
