/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* syslog(2) permissions (Linux check_syslog_permissions): with
 * kernel.dmesg_restrict every action takes CAP_SYSLOG; without it a user may
 * read the log (3) and ask its size (10), and every other action (read-clear,
 * clear, console off/on/level, unread count) still takes it. Root may do all.
 * SYSLOGCAP_CURRENT=1 checks only the setting the system has, for a host
 * whose sysctl is not to be changed. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#define NOBODY 65534
static char buf[4096];

static int set_restrict(const char *v)
{
	int fd = open("/proc/sys/kernel/dmesg_restrict", O_WRONLY);
	if (fd < 0) return -1;
	int r = write(fd, v, 1) == 1 ? 0 : -1;
	close(fd);
	return r;
}

/* as nobody: each action's result, 1 allowed, 0 EPERM, -1 anything else */
static int as_user(int type)
{
	pid_t c = fork();
	if (c == 0) {
		if (setgid(NOBODY) || setuid(NOBODY)) _exit(3);
		int len = (type == 8) ? 7 : (int)sizeof buf;
		errno = 0;
		long r = syscall(SYS_syslog, type, (type >= 2 && type <= 4) ? buf : NULL, len);
		_exit(r >= 0 ? 1 : errno == EPERM ? 0 : 2);
	}
	int st = 0;
	waitpid(c, &st, 0);
	return WIFEXITED(st) && WEXITSTATUS(st) <= 1 ? WEXITSTATUS(st) : -1;
}

/* 2 (read) waits for new text, and 6/7 would quiet the console: left out */
static const int types[] = { 3, 10, 4, 5, 8, 9 };
static const char *const tname[] = { "read-all", "size", "read-clear", "clear", "console-level", "unread" };

int main(void)
{
	int bad = 0;
	char old = '1';
	int fd = open("/proc/sys/kernel/dmesg_restrict", O_RDONLY);
	if (fd >= 0) { if (read(fd, &old, 1) != 1) old = '1'; close(fd); }
	int current = getenv("SYSLOGCAP_CURRENT") != NULL;
	for (int restrict_on = 1; restrict_on >= 0; restrict_on--) {
		if (current && restrict_on != (old != '0')) continue;
		if (!current && set_restrict(restrict_on ? "1" : "0")) { printf("FAIL set dmesg_restrict\n"); return 1; }
		for (unsigned i = 0; i < sizeof types / sizeof types[0]; i++) {
			int want = !restrict_on && (types[i] == 3 || types[i] == 10);
			int got = as_user(types[i]);
			if (got != want) { printf("FAIL restrict=%d %s got=%d want=%d\n", restrict_on, tname[i], got, want); bad++; }
		}
	}
	/* root: the size and a read still work */
	if (syscall(SYS_syslog, 10, NULL, 0) <= 0 || syscall(SYS_syslog, 3, buf, (int)sizeof buf) <= 0) {
		printf("FAIL root read errno=%d\n", errno); bad++;
	}
	char v[2] = { old, 0 };
	if (!current) set_restrict(v);
	if (!bad) printf("OK\n");
	return bad != 0;
}
