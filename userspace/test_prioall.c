// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* setpriority/getpriority with PRIO_PGRP and PRIO_USER act on every member of
 * the group or every process of the user, as Linux: a child in its own group
 * and of its own uid is set from the parent; an unknown group is ESRCH; an
 * unprivileged user setting another user's group is EPERM. Ranix acted on the
 * caller alone and said ESRCH for any other group (LTP setpriority01). Run as
 * root. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); goto out; } while (0)
#define UID 23456

int main(void)
{
	int p[2], rc = 1;
	if (getuid() != 0) { puts("OK"); return 0; }   /* needs root to setuid */
	if (pipe(p)) return 1;
	pid_t c = fork();
	if (c == 0) {
		setpgid(0, 0);
		if (setuid(UID)) _exit(1);
		if (write(p[1], "r", 1) != 1) _exit(1);
		pause();
		_exit(0);
	}
	char ch;
	if (read(p[0], &ch, 1) != 1) FAIL("child");
	if (setpriority(PRIO_PGRP, c, 7)) FAIL("PRIO_PGRP set: errno %d", errno);
	errno = 0;
	if (getpriority(PRIO_PGRP, c) != 7 || errno) FAIL("PRIO_PGRP get %d", getpriority(PRIO_PGRP, c));
	if (getpriority(PRIO_PROCESS, c) != 7) FAIL("the member's own nice is %d", getpriority(PRIO_PROCESS, c));
	if (setpriority(PRIO_USER, UID, 3)) FAIL("PRIO_USER set: errno %d", errno);
	if (getpriority(PRIO_USER, UID) != 3 || getpriority(PRIO_PROCESS, c) != 3) FAIL("PRIO_USER get %d", getpriority(PRIO_USER, UID));
	if (getpriority(PRIO_PROCESS, 0) == 3) FAIL("PRIO_USER of another uid changed the caller");
	if (setpriority(PRIO_PGRP, 999999, 1) != -1 || errno != ESRCH) FAIL("unknown group: errno %d", errno);
	errno = 0;
	if (getpriority(PRIO_USER, 54321) != -1 || errno != ESRCH) FAIL("unknown user get: errno %d", errno);
	pid_t d = fork();
	if (d == 0) {   /* another unprivileged user: not allowed on c's group */
		if (setuid(UID + 1)) _exit(9);
		_exit(setpriority(PRIO_PGRP, c, 10) == -1 && errno == EPERM ? 0 : 1);
	}
	int st;
	waitpid(d, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) FAIL("other user's group: status %x", st);
	puts("OK");
	rc = 0;
out:
	kill(c, SIGKILL);
	waitpid(c, NULL, 0);
	return rc;
}
