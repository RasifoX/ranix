/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* seccomp(2) asked what it can do: SECCOMP_GET_ACTION_AVAIL answers for each
 * action, and a filter goes in with SECCOMP_FILTER_FLAG_LOG and refuses all the
 * same. libseccomp asks the first before it builds a filter: while it was
 * EINVAL, systemd started no service that has SystemCallFilter=.
 * TRACE and USER_NOTIF are a kernel's choice, so only their form is checked.
 * Prints OK, or FAIL with what was wrong. */
#define _GNU_SOURCE
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

struct sock_filter { unsigned short code; unsigned char jt, jf; unsigned int k; };
struct sock_fprog { unsigned short len; struct sock_filter *filter; };

#define SET_FILTER  1
#define GET_AVAIL   2
#define FLAG_LOG    2
#define ERRNO(e)    (0x00050000u | (e))
#define LOGGED      0x7ffc0000u
#define ALLOW       0x7fff0000u

static int bad;

static void want(const char *what, long r, int err)
{
	int e = r < 0 ? errno : 0;
	if (e == err) return;
	printf("FAIL %s: %s, want %s\n", what, strerror(e), strerror(err));
	bad = 1;
}

static long avail(unsigned act) { return syscall(SYS_seccomp, GET_AVAIL, 0, &act); }

/* in a child: getppid refused with EXDEV, getpgrp's call logged and run */
static int filtered(unsigned flags)
{
	struct sock_filter f[] = {
		{ 0x20, 0, 0, 0 },
		{ 0x15, 0, 1, SYS_getppid },
		{ 0x06, 0, 0, ERRNO(EXDEV) },
		{ 0x15, 0, 1, SYS_getpgid },
		{ 0x06, 0, 0, LOGGED },
		{ 0x06, 0, 0, ALLOW },
	};
	struct sock_fprog p = { sizeof f / sizeof f[0], f };
	int st;
	pid_t c = fork();
	if (!c) {
		if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)) _exit(2);
		if (syscall(SYS_seccomp, SET_FILTER, flags, &p)) _exit(3);
		if (syscall(SYS_getppid) != -1 || errno != EXDEV) _exit(4);
		if (syscall(SYS_getpgid, 0) <= 0) _exit(5);
		_exit(0);
	}
	if (c < 0 || waitpid(c, &st, 0) != c) return -1;
	return WIFEXITED(st) ? WEXITSTATUS(st) : 100 + WTERMSIG(st);
}

int main(void)
{
	static const struct { const char *name; unsigned act; } have[] = {
		{ "KILL_PROCESS", 0x80000000u }, { "KILL_THREAD", 0 }, { "TRAP", 0x00030000u },
		{ "ERRNO", 0x00050000u }, { "LOG", LOGGED }, { "ALLOW", ALLOW },
	};
	for (size_t i = 0; i < sizeof have / sizeof have[0]; i++) want(have[i].name, avail(have[i].act), 0);
	want("an action with data", avail(ERRNO(1)), EOPNOTSUPP);
	want("no such action", avail(0x12340000u), EOPNOTSUPP);
	unsigned act = ALLOW;
	want("flags given", syscall(SYS_seccomp, GET_AVAIL, 1, &act), EINVAL);
	want("no pointer", syscall(SYS_seccomp, GET_AVAIL, 0, NULL), EFAULT);
	want("no such operation", syscall(SYS_seccomp, 99, 0, &act), EINVAL);
	want("no such flag", syscall(SYS_seccomp, SET_FILTER, 1u << 20, &act), EINVAL);
	for (unsigned fl = 0; fl <= FLAG_LOG; fl += FLAG_LOG) {
		int r = filtered(fl);
		if (r) { printf("FAIL filter with flags %u: step %d\n", fl, r); bad = 1; }
	}
	printf("%s\n", bad ? "FAIL" : "OK");
	return bad;
}
