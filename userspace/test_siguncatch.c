/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* SIGKILL and SIGSTOP are uncatchable: sigaction() must reject them (EINVAL),
 * while an ordinary signal like SIGTERM is accepted. Asking for their action is
 * no change and works; one buffer may take the old action and give the new. */
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>

/* room for any ABI's struct; the handler is its first field but on MIPS */
static union { uintptr_t handler; uint64_t room[20]; } k, now;

int main(void)
{
	struct sigaction sa;
	__builtin_memset(&sa, 0, sizeof(sa));
	sa.sa_handler = SIG_IGN;

	struct sigaction old;
	if (sigaction(SIGKILL, 0, &old) || old.sa_handler != SIG_DFL || sigaction(SIGSTOP, 0, &old)) { puts("FAIL reading"); return 0; }
	struct sigaction full = sa;
	sigfillset(&full.sa_mask);
	if (sigaction(SIGUSR1, &full, 0) || sigaction(SIGUSR1, 0, &old) || !sigismember(&old.sa_mask, SIGHUP) ||
	    sigismember(&old.sa_mask, SIGKILL) || sigismember(&old.sa_mask, SIGSTOP)) { puts("FAIL mask"); return 0; }
#ifndef __mips__
	k.handler = (uintptr_t)SIG_IGN;
	if (syscall(SYS_rt_sigaction, SIGUSR2, &k, &k, 8) || k.handler != (uintptr_t)SIG_DFL ||
	    syscall(SYS_rt_sigaction, SIGUSR2, 0, &now, 8) || now.handler != (uintptr_t)SIG_IGN) { puts("FAIL one buffer"); return 0; }
#endif

	int k = sigaction(SIGKILL, &sa, 0);
	int s = sigaction(SIGSTOP, &sa, 0);
	int t = sigaction(SIGTERM, &sa, 0);

	puts((k < 0 && s < 0 && t == 0) ? "OK" : "FAIL");
	return 0;
}
