// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* x86 debug registers through ptrace, checked as Linux's: u_debugreg takes a
 * user address (a kernel one is EINVAL, LTP ptrace08) and reads back what was
 * written last (LTP ptrace10); DR7 refuses an I/O breakpoint (EINVAL) and
 * takes a write watchpoint, reading it back. Ranix dropped these writes and
 * read 0. (Arming them waits for a #DB entry safe against CVE-2018-8897.)
 * Other architectures: OK. */
#include <errno.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__x86_64__)
#include <sys/user.h>
#define DR(n) ((void *)(offsetof(struct user, u_debugreg) + (n) * sizeof(long)))
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); kill(c, SIGKILL); waitpid(c, NULL, 0); return 1; } while (0)

static volatile int watched;

int main(void)
{
	pid_t c = fork();
	if (c == 0) {
		ptrace(PTRACE_TRACEME, 0, 0, 0);
		raise(SIGSTOP);
		watched = 42;   /* the watchpoint fires here */
		_exit(watched == 42 ? 0 : 1);
	}
	int st;
	waitpid(c, &st, 0);
	if (!WIFSTOPPED(st)) FAIL("no first stop");
	errno = 0;
	if (ptrace(PTRACE_POKEUSER, c, DR(0), (void *)0xffffffff81000000UL) == 0 || errno != EINVAL)
		FAIL("a kernel address in DR0: %s, Linux EINVAL", errno ? strerror(errno) : "taken");
	ptrace(PTRACE_POKEUSER, c, DR(0), (void *)0x1000);
	if (ptrace(PTRACE_POKEUSER, c, DR(0), (void *)&watched)) FAIL("DR0 <- &watched: %s", strerror(errno));
	errno = 0;
	long v = ptrace(PTRACE_PEEKUSER, c, DR(0), 0);
	if (errno || v != (long)&watched) FAIL("DR0 reads %#lx, %p was written last", v, (void *)&watched);
	long io = 1 | (2L << 16) | (3L << 18);
	errno = 0;
	if (ptrace(PTRACE_POKEUSER, c, DR(7), (void *)io) == 0 || errno != EINVAL) FAIL("an I/O breakpoint in DR7 was taken");
	long w = 1 | (1L << 16) | (3L << 18);   /* L0, write, 4 bytes */
	if (ptrace(PTRACE_POKEUSER, c, DR(7), (void *)w)) FAIL("DR7 write watchpoint: %s", strerror(errno));
	errno = 0;
	if (ptrace(PTRACE_PEEKUSER, c, DR(7), 0) != w || errno) FAIL("DR7 does not read back the watchpoint written");
	kill(c, SIGKILL);
	waitpid(c, NULL, 0);
	puts("OK");
	return 0;
}
#else
int main(void) { puts("OK"); return 0; }
#endif
