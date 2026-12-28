/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Whose insides may a task look at (ptrace(2), "Ptrace access mode checking")?
 * Same ids are not enough: the other's permitted capabilities must be among
 * one's own, or one holds CAP_SYS_PTRACE over its user namespace. Asked by
 * attach, /proc/PID/mem, process_vm_readv and pidfd_getfd, of tasks of user
 * 1000 with and without a capability and in a user namespace of their own; and
 * PTRACE_TRACEME asks it of the parent. Run as root. Last line OK, or the
 * number of failures. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define NET_RAW (1u << 13)
#define NET_ADMIN (1u << 12)
static int fails, mark = 77, proc;   /* /proc, opened as root: its path may not be for all */

static void caps(uint32_t permitted, uint32_t effective)
{
	struct { uint32_t v; int pid; } h = { 0x20080522, 0 };
	struct { uint32_t e, p, i; } d[2] = { { effective, permitted, 0 }, { 0, 0, 0 } };
	if (syscall(SYS_capset, &h, d)) { printf("FAIL capset: %s\n", strerror(errno)); fflush(stdout); }
}

/* user 1000 with these capabilities alone, open to its like */
static void become(uint32_t permitted, uint32_t effective)
{
	prctl(PR_SET_KEEPCAPS, 1);
	if (setgroups(0, NULL) || setresgid(1000, 1000, 1000) || setresuid(1000, 1000, 1000)) { puts("FAIL setuid"); _exit(9); }
	caps(permitted, effective);
	prctl(PR_SET_DUMPABLE, 1);
}

static pid_t target(uint32_t permitted, int ns)
{
	int p[2];
	char c;
	if (pipe(p)) return -1;
	pid_t t = fork();
	if (!t) {
		become(permitted, permitted);
		prctl(PR_SET_PDEATHSIG, SIGKILL);
		if (ns && unshare(CLONE_NEWUSER)) { printf("FAIL unshare: %s\n", strerror(errno)); fflush(stdout); }
		write(p[1], "x", 1);
		for (;;) pause();
	}
	read(p[0], &c, 1);
	close(p[0]); close(p[1]);
	return t;
}

/* bits of what the caller may do to t: 1 attach, 2 /proc/PID/mem, 4 process_vm_readv, 8 pidfd_getfd */
static int may(pid_t t)
{
	int r = 0, v = 0;
	char path[64];
	struct iovec l = { &v, sizeof v }, o = { &mark, sizeof mark };
	snprintf(path, sizeof path, "%d/mem", t);
	int fd = openat(proc, path, O_RDONLY);
	if (fd >= 0) { if (pread(fd, &v, sizeof v, (off_t)(uintptr_t)&mark) == sizeof v && v == 77) r |= 2; close(fd); }
	if (process_vm_readv(t, &l, 1, &o, 1, 0) == sizeof v) r |= 4;
	int pf = (int)syscall(434 /* pidfd_open */, t, 0);
	fd = (int)syscall(438 /* pidfd_getfd */, pf, 1, 0);
	if (fd >= 0) { r |= 8; close(fd); }
	close(pf);
	if (!ptrace(PTRACE_ATTACH, t, 0, 0)) {
		int st;
		r |= 1;
		waitpid(t, &st, __WALL);
		ptrace(PTRACE_DETACH, t, 0, 0);
	}
	return r;
}

static void ask(const char *what, uint32_t permitted, uint32_t effective, int root, int ns, pid_t t, int want)
{
	int st;
	fflush(stdout);
	pid_t c = fork();
	if (!c) {
		if (!root) become(permitted, effective);
		if (ns && unshare(CLONE_NEWUSER)) { printf("FAIL unshare: %s\n", strerror(errno)); fflush(stdout); }
		_exit(may(t));
	}
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st) != want) {
		printf("FAIL %s: allowed %x, want %x (1 attach, 2 mem, 4 readv, 8 getfd)\n", what, WEXITSTATUS(st), want);
		fails++;
	}
}

/* the child holds more than its parent when it asks to be traced */
static void traceme(uint32_t parent, uint32_t child, int want)
{
	int st;
	fflush(stdout);
	pid_t c = fork();
	if (!c) {
		int p[2];
		become(parent | child, parent | child);
		if (pipe(p)) _exit(9);
		pid_t g = fork();
		if (!g) {
			char x;
			caps(child, child);
			read(p[0], &x, 1);
			_exit(ptrace(PTRACE_TRACEME, 0, 0, 0) ? errno : 0);
		}
		caps(parent, parent);
		write(p[1], "x", 1);
		waitpid(g, &st, 0);
		_exit(WIFEXITED(st) ? WEXITSTATUS(st) : 99);
	}
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st) != want) {
		printf("FAIL traceme, parent %x, child %x: %d, want %d\n", parent, child, WEXITSTATUS(st), want);
		fails++;
	}
}

int main(void)
{
	int y = open("/proc/sys/kernel/yama/ptrace_scope", O_WRONLY);
	if (y >= 0) { write(y, "0", 1); close(y); }
	proc = open("/proc", O_RDONLY | O_DIRECTORY);
	pid_t plain = target(0, 0), more = target(NET_RAW, 0), inside = target(0, 1);
	ask("nothing asks nothing", 0, 0, 0, 0, plain, 15);
	ask("nothing asks a capability", 0, 0, 0, 0, more, 0);
	ask("another capability asks a capability", NET_ADMIN, NET_ADMIN, 0, 0, more, 0);
	ask("the same capability", NET_RAW, NET_RAW, 0, 0, more, 15);
	ask("more capabilities", NET_RAW | NET_ADMIN, NET_RAW | NET_ADMIN, 0, 0, more, 15);
	ask("root", 0, 0, 1, 0, more, 15);
	ask("who made the namespace, of a task inside", 0, 0, 0, 0, inside, 15);
	ask("from a namespace of one's own, of a task outside", 0, 0, 0, 1, plain, 0);
	ask("from a namespace of one's own, of another's", 0, 0, 0, 1, inside, 0);
	traceme(0, 0, 0);
	traceme(NET_RAW, NET_RAW, 0);
	traceme(0, NET_RAW, EPERM);
	kill(plain, 9); kill(more, 9); kill(inside, 9);
	while (wait(NULL) > 0) ;
	if (fails) printf("FAILED %d\n", fails); else printf("OK\n");
	return fails != 0;
}
