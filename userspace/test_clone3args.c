// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* clone3 and clone as Linux. clone3 checks its struct: under 64 bytes EINVAL,
 * over a page E2BIG, unknown trailing bytes must be zero (E2BIG); handlers
 * shared without the address space, a thread without the handlers, an invalid
 * exit signal and a stack without a size are EINVAL; a bad pidfd address is
 * EFAULT and makes no child. The exit signal is what the parent gets (SIGUSR2
 * with CLD_EXITED and the child's pid; Ranix sent SIGCHLD), clone with signal 0
 * sends none, and CLONE_PIDFD gives an fd that signals the child (Ranix wrote
 * nothing: LTP clone301, clone302). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#ifndef CLONE_PIDFD
#define CLONE_PIDFD 0x1000
#endif
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef __WALL
#define __WALL 0x40000000
#endif
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

struct args { uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls,
              set_tid, set_tid_size, cgroup; uint64_t extra[2]; };

static long c3(struct args *a, size_t sz) { return syscall(435, a, sz); }

/* clone3 that must fail with want, and must not have made a child */
static int bad(const char *what, struct args *a, size_t sz, int want)
{
	long r = c3(a, sz);
	if (r == 0) _exit(0);
	if (r > 0) { waitpid((pid_t)r, NULL, __WALL); printf("FAIL %s: clone3 made a child, want errno %d\n", what, want); return 1; }
	if (errno != want) { printf("FAIL %s: errno %d, want %d\n", what, errno, want); return 1; }
	return 0;
}

int main(void)
{
	struct args a;
	memset(&a, 0, sizeof a);
	a.exit_signal = SIGCHLD;
	int f = 0;
	f |= bad("size 0", &a, 0, EINVAL);
	f |= bad("size 63", &a, 63, EINVAL);
	f |= bad("size over a page", &a, 4097, E2BIG);
	a.extra[1] = 1;
	f |= bad("nonzero trailing bytes", &a, sizeof a, E2BIG);
	a.extra[1] = 0;
	a.flags = CLONE_SIGHAND;
	f |= bad("CLONE_SIGHAND without CLONE_VM", &a, 64, EINVAL);
	a.flags = CLONE_THREAD | CLONE_VM;
	f |= bad("CLONE_THREAD without CLONE_SIGHAND", &a, 64, EINVAL);
	a.flags = 0; a.exit_signal = 65;
	f |= bad("exit signal 65", &a, 64, EINVAL);
	a.exit_signal = SIGCHLD; a.stack = 0x10000;
	f |= bad("stack without a size", &a, 64, EINVAL);
	a.stack = 0; a.flags = CLONE_PIDFD; a.pidfd = 1;
	f |= bad("pidfd at a bad address", &a, 64, EFAULT);
	if (f) return 1;
	if (waitpid(-1, NULL, WNOHANG | __WALL) != -1 || errno != ECHILD) FAIL("a failed clone3 left a child");

	/* the exit signal: SIGUSR2 with the child's siginfo */
	sigset_t set;
	sigemptyset(&set);
	sigaddset(&set, SIGUSR2);
	sigaddset(&set, SIGCHLD);
	sigprocmask(SIG_BLOCK, &set, NULL);
	memset(&a, 0, sizeof a);
	a.exit_signal = SIGUSR2;
	long pid = c3(&a, sizeof a);
	if (pid == 0) _exit(7);
	if (pid < 0) FAIL("clone3 exit_signal SIGUSR2: errno %d", errno);
	siginfo_t si;
	struct timespec ts = { 5, 0 };
	int sig = sigtimedwait(&set, &si, &ts);
	if (sig != SIGUSR2) FAIL("the parent got signal %d at the child's exit, want SIGUSR2 (%d)", sig, SIGUSR2);
	if (si.si_code != CLD_EXITED || si.si_pid != pid || si.si_status != 7)
		FAIL("SIGUSR2 siginfo: code %d pid %d status %d, want CLD_EXITED %ld 7", si.si_code, si.si_pid, si.si_status, pid);
	int st;
	if (waitpid((pid_t)pid, &st, __WALL) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 7) FAIL("reaping the SIGUSR2 child");

	/* clone(2) with exit signal 0 sends nothing */
	pid = syscall(SYS_clone, 0L, 0L, 0L, 0L, 0L);
	if (pid == 0) _exit(0);
	if (pid < 0) FAIL("clone signal 0: errno %d", errno);
	if (waitpid((pid_t)pid, &st, __WALL) != pid) FAIL("reaping the signal-0 child");
	sigset_t pend;
	sigpending(&pend);
	if (sigismember(&pend, SIGCHLD) || sigismember(&pend, SIGUSR2)) FAIL("a child cloned with exit signal 0 sent a signal");

	/* CLONE_PIDFD: the fd signals the child */
	int pfd = -1;
	memset(&a, 0, sizeof a);
	a.flags = CLONE_PIDFD;
	a.pidfd = (uintptr_t)&pfd;
	a.exit_signal = SIGCHLD;
	pid = c3(&a, sizeof a);
	if (pid == 0) { for (;;) pause(); }
	if (pid < 0) FAIL("clone3 CLONE_PIDFD: errno %d", errno);
	if (pfd < 0) { kill((pid_t)pid, SIGKILL); FAIL("CLONE_PIDFD wrote no fd"); }
	if (syscall(424, pfd, SIGKILL, NULL, 0)) { kill((pid_t)pid, SIGKILL); FAIL("pidfd_send_signal on the clone's pidfd: errno %d", errno); }
	if (waitpid((pid_t)pid, &st, __WALL) != pid || !WIFSIGNALED(st) || WTERMSIG(st) != SIGKILL) FAIL("the pidfd's SIGKILL did not end the child");
	close(pfd);

	/* clone(2): CLONE_PIDFD with CLONE_PARENT_SETTID share an argument */
	if (syscall(SYS_clone, (long)(CLONE_PIDFD | CLONE_PARENT_SETTID | SIGCHLD), 0L, &pfd, 0L, 0L) != -1 || errno != EINVAL)
		FAIL("clone CLONE_PIDFD|CLONE_PARENT_SETTID: errno %d, want EINVAL", errno);
	puts("OK");
	return 0;
}
