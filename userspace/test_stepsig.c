/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A tracer may answer a step or a breakpoint with a signal (ptrace(2), the data of
 * PTRACE_SINGLESTEP and PTRACE_CONT): the program gets that one in place of the SIGTRAP. */
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile int usr1, usr2, trap;
static void on(int s) { if (s == SIGUSR1) usr1++; else if (s == SIGUSR2) usr2++; else trap++; }

int main(void)
{
	int st, bad = 0;
	pid_t p = fork();
	if (p == 0) {
		signal(SIGUSR1, on); signal(SIGUSR2, on); signal(SIGTRAP, on);
		ptrace(PTRACE_TRACEME, 0, 0, 0);
		raise(SIGSTOP);
		for (volatile int i = 0; i < 2000; i++) ;
		__asm__ volatile("int3");
		__asm__ volatile("int3");
		raise(SIGTRAP);              /* sent, no fault */
		_exit(usr1 * 16 + usr2 * 4 + trap);
	}
	waitpid(p, &st, 0);
	for (int n = 0; n < 1000; n++) {
		if (ptrace(PTRACE_SINGLESTEP, p, 0, n == 500 ? SIGUSR1 : 0) || waitpid(p, &st, 0) != p || !WIFSTOPPED(st) || WSTOPSIG(st) != SIGTRAP) {
			printf("FAIL step %d: status 0x%x\n", n, st); bad++; break;
		}
	}
	siginfo_t si;
	const int give[] = { 0, SIGUSR2, 0, SIGTRAP }, code[] = { 0, SI_KERNEL, SI_KERNEL, SI_TKILL };
	for (int k = 1; k < 4; k++) {
		ptrace(PTRACE_CONT, p, 0, k == 1 ? 0 : give[k - 1]);
		waitpid(p, &st, 0);
		memset(&si, 0, sizeof si);
		ptrace(PTRACE_GETSIGINFO, p, 0, &si);
		if (!WIFSTOPPED(st) || WSTOPSIG(st) != SIGTRAP || si.si_code != code[k]) { printf("FAIL stop %d: status 0x%x code %d\n", k, st, si.si_code); bad++; }
	}
	ptrace(PTRACE_CONT, p, 0, SIGTRAP);
	waitpid(p, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st) != 16 + 4 + 1) { printf("FAIL handlers ran: status 0x%x\n", st); bad++; }
	puts(bad ? "FAIL" : "OK");
	return bad != 0;
}
