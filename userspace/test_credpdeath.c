/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The parent-death signal is dropped whenever the effective or filesystem
 * uid or gid changes, by any of the set*id calls, and kept when the ids stay
 * the same (Linux commit_creds). Each case runs in its own child, as root. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/fsuid.h>
#include <sys/prctl.h>
#include <sys/wait.h>

#define NOBODY 65534

static int change(int which)
{
	switch (which) {
	case 0: return setresuid(NOBODY, NOBODY, NOBODY);
	case 1: return setuid(NOBODY);
	case 2: return setreuid(-1, NOBODY);
	case 3: return setresgid(NOBODY, NOBODY, NOBODY);
	case 4: return setgid(NOBODY);
	case 5: return setregid(-1, NOBODY);
	case 6: setfsuid(NOBODY); return 0;
	case 7: setfsgid(NOBODY); return 0;
	case 8: return setuid(0);            /* the same ids: nothing changes */
	case 9: return setresgid(-1, -1, -1);
	}
	return -1;
}
static const char *const names[] = { "setresuid", "setuid", "setreuid", "setresgid", "setgid",
                                     "setregid", "setfsuid", "setfsgid", "same-uid", "same-gid" };
#define KEPT_FROM 8

int main(void)
{
	int bad = 0;
	for (int i = 0; i < 10; i++) {
		pid_t c = fork();
		if (c == 0) {
			if (prctl(PR_SET_PDEATHSIG, SIGUSR1, 0, 0, 0)) _exit(10);
			if (change(i)) _exit(11);
			int s = -1;
			if (prctl(PR_GET_PDEATHSIG, &s, 0, 0, 0)) _exit(12);
			int want = i >= KEPT_FROM ? SIGUSR1 : 0;
			_exit(s == want ? 0 : 13);
		}
		int st = 0;
		waitpid(c, &st, 0);
		if (!WIFEXITED(st) || WEXITSTATUS(st)) {
			printf("FAIL %s status=%x\n", names[i], st);
			bad++;
		}
	}
	if (!bad) printf("OK\n");
	return bad != 0;
}
