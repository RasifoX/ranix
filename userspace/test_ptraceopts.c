/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ptrace options that were taken and did nothing: PTRACE_O_TRACEVFORK stops the
 * parent of a vfork before the child has gone on and TRACEVFORKDONE after, both
 * with the child as the message; TRACEFORK alone does not follow a vfork.
 * PTRACE_O_TRACESECCOMP stops at a filter's SECCOMP_RET_TRACE with its data; the
 * tracer lets the call run, makes it another, or skips it with a result of its
 * own; without the option the call is ENOSYS. SUSPEND_SECCOMP turns the filters
 * off. A call changed at a plain syscall entry stop is the one that runs. OK, or
 * what differs. As root; x86-64 only (orig_rax). */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __x86_64__
#define EVENT(st) ((st) >> 16)
#define O_VFORK 4
#define O_VFORKDONE 0x20
#define O_SECCOMP 0x80
#define O_SUSPEND (1 << 21)

struct insn { unsigned short code; unsigned char jt, jf; unsigned k; };
struct prog { unsigned short len; struct insn *f; };
static int bad;

static void check(int ok, const char *what, long got)
{
	if (ok) return;
	printf("FAIL %s (%#lx)\n", what, got);
	bad = 1;
}

/* getppid gets action, all else runs */
static void filter(unsigned action)
{
	struct insn f[] = { { 0x20, 0, 0, 0 }, { 0x15, 0, 1, SYS_getppid }, { 6, 0, 0, action }, { 6, 0, 0, 0x7fff0000 } };
	struct prog pr = { 4, f };
	prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
	if (prctl(PR_SET_SECCOMP, 2, &pr)) _exit(99);
}

static pid_t start(int (*fn)(void), long opts, const char *what)
{
	int st;
	pid_t p = fork();
	if (!p) {
		ptrace(PTRACE_TRACEME, 0, 0, 0);
		raise(SIGSTOP);
		_exit(fn());
	}
	waitpid(p, &st, 0);
	check(!ptrace(PTRACE_SETOPTIONS, p, 0, opts), what, errno);
	return p;
}

static int do_vfork(void)
{
	pid_t c = vfork();
	if (!c) _exit(3);
	int st;
	waitpid(c, &st, 0);
	return WEXITSTATUS(st);
}

static void vforks(long opts, int want, const char *what)
{
	int st, seen = 0, w;
	unsigned long child = 0, msg = 0;
	pid_t p = start(do_vfork, opts, what);
	ptrace(PTRACE_CONT, p, 0, 0);
	while ((w = waitpid(-1, &st, __WALL)) > 0) {
		if (!WIFSTOPPED(st)) {
			if (w == p) check(st == 3 << 8, "the vfork's parent", st);
			continue;
		}
		if (w == p && EVENT(st)) {
			seen = seen << 4 | EVENT(st);
			ptrace(PTRACE_GETEVENTMSG, p, 0, &msg);
			if (!child) child = msg;
			check(msg > 1 && msg == child, "the vfork event's message", (long)msg);
		}
		ptrace(PTRACE_CONT, w, 0, 0);
	}
	check(seen == want, what, seen);
}

/* getppid's result as an exit status: 0 its real one, 1 the pid, 2 ENOSYS, 3 what the tracer gave */
static int ask(void)
{
	long r = syscall(SYS_getppid);
	return r == getppid() && errno != ENOSYS ? 0 : r == getpid() ? 1 : r == -1 && errno == ENOSYS ? 2 : r == 4242 ? 3 : 4;
}
static int traced_call(void) { filter(0x7ff00000 | 77); long r = syscall(SYS_getppid); return r == getpid() ? 1 : r == 4242 ? 3 : r == -1 && errno == ENOSYS ? 2 : r > 0 ? 0 : 4; }
static int refused_call(void) { filter(0x00050000 | EPERM); return syscall(SYS_getppid) > 0 ? 0 : errno; }

/* at the first stop for getppid: number nr (0: as it is), and rax for a skipped one */
static void change(pid_t p, long nr)
{
	if (!nr) return;
	ptrace(PTRACE_POKEUSER, p, offsetof(struct user, regs.orig_rax), nr);
	if (nr == -1) ptrace(PTRACE_POKEUSER, p, offsetof(struct user, regs.rax), 4242);
}

static void seccomp(long opts, long nr, int want, const char *what)
{
	int st = 0, stops = 0;
	unsigned long msg = 0;
	pid_t p = start(traced_call, opts, what);
	ptrace(PTRACE_CONT, p, 0, 0);
	while (waitpid(p, &st, 0) == p && WIFSTOPPED(st)) {
		if (EVENT(st) == 7) {
			stops++;
			ptrace(PTRACE_GETEVENTMSG, p, 0, &msg);
			check(msg == 77, "the filter's data", (long)msg);
			change(p, nr);
		}
		ptrace(PTRACE_CONT, p, 0, 0);
	}
	check(stops == (opts != 0), "seccomp stops", stops);
	check(st == want << 8, what, st);
}

static void entry(long nr, int want, const char *what)
{
	int st = 0, done = 0;
	pid_t p = start(ask, 1, what);
	ptrace(PTRACE_SYSCALL, p, 0, 0);
	while (waitpid(p, &st, 0) == p && WIFSTOPPED(st)) {
		if (!done && ptrace(PTRACE_PEEKUSER, p, offsetof(struct user, regs.orig_rax), 0) == SYS_getppid) {
			change(p, nr);
			done = 1;
		}
		ptrace(PTRACE_SYSCALL, p, 0, 0);
	}
	check(st == want << 8, what, st);
}

int main(void)
{
	int st;
	vforks(O_VFORK | O_VFORKDONE, 0x25, "vfork: events 2 then 5");
	vforks(O_VFORKDONE, 5, "vfork: event 5 alone");
	vforks(2, 0, "TRACEFORK followed a vfork");
	seccomp(O_SECCOMP, 0, 0, "the traced call runs");
	seccomp(O_SECCOMP, SYS_getpid, 1, "the traced call made getpid");
	seccomp(O_SECCOMP, -1, 3, "the traced call skipped");
	seccomp(0, 0, 2, "no tracer's option: ENOSYS");
	entry(SYS_getpid, 1, "a call changed at its entry");
	entry(-1, 3, "a call skipped at its entry");
	pid_t p = start(refused_call, O_SUSPEND, "SUSPEND_SECCOMP");
	ptrace(PTRACE_CONT, p, 0, 0);
	waitpid(p, &st, 0);
	check(st == 0, "a filter ran under SUSPEND_SECCOMP", st);
	if (!bad) puts("OK");
	return bad;
}
#else
int main(void) { puts("OK"); return 0; }
#endif
