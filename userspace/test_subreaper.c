// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* PR_SET_CHILD_SUBREAPER: a process marked subreaper adopts orphaned
 * descendants instead of init. The parent marks itself, forks A, A forks B and
 * exits; B's parent becomes the parent, which reaps B. The flag reads back 1,
 * and a forked child does not inherit it.
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef PR_SET_CHILD_SUBREAPER
#define PR_SET_CHILD_SUBREAPER 36
#define PR_GET_CHILD_SUBREAPER 37
#endif

static int fails;
#define FAIL(...) do { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } while (0)

static void msleep(int ms)
{
	struct timespec ts = { 0, ms * 1000000L };
	nanosleep(&ts, NULL);
}

int main(void)
{
	pid_t me = getpid();
	int v = -1;

	if (prctl(PR_GET_CHILD_SUBREAPER, &v, 0, 0, 0) != 0 || v != 0) FAIL("initial GET: v=%d errno %d", v, errno);
	if (prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0) != 0) { FAIL("SET errno %d", errno); puts("FAIL"); return 1; }
	v = -1;
	if (prctl(PR_GET_CHILD_SUBREAPER, &v, 0, 0, 0) != 0 || v != 1) FAIL("GET after SET: v=%d errno %d", v, errno);

	/* a forked child starts without the flag */
	int pf[2];
	if (pipe(pf) != 0) { FAIL("pipe"); puts("FAIL"); return 1; }
	pid_t k = fork();
	if (k == 0) {
		int cv = -1;
		if (prctl(PR_GET_CHILD_SUBREAPER, &cv, 0, 0, 0) != 0) cv = -2;
		char c = (char)('0' + cv);
		(void)!write(pf[1], &c, 1);
		_exit(0);
	}
	char c = 0;
	if (read(pf[0], &c, 1) != 1 || c != '0') FAIL("forked child read %c, want 0", c ? c : '?');
	waitpid(k, NULL, 0);

	/* A forks B and exits; B waits to be adopted, reports its ppid */
	int pb[2];
	if (pipe(pb) != 0) { FAIL("pipe"); puts("FAIL"); return 1; }
	pid_t a = fork();
	if (a == 0) {
		pid_t b = fork();
		if (b == 0) {
			int ok = 0;
			for (int i = 0; i < 200; i++) {   /* up to 2 s */
				if (getppid() == me) { ok = 1; break; }
				msleep(10);
			}
			(void)!write(pb[1], ok ? "Y" : "N", 1);
			_exit(ok ? 0 : 3);
		}
		_exit(b < 0 ? 2 : 0);
	}
	int st = 0;
	if (waitpid(a, &st, 0) != a || !WIFEXITED(st) || WEXITSTATUS(st) != 0) FAIL("A status 0x%x", st);

	char r = 0;
	if (read(pb[0], &r, 1) != 1 || r != 'Y') FAIL("B's getppid never became the subreaper");

	/* the subreaper's wait reaps the orphan B (poll: it may still be exiting) */
	pid_t got = -1;
	for (int i = 0; i < 200; i++) {
		got = waitpid(-1, &st, WNOHANG);
		if (got != 0) break;
		msleep(10);
	}
	if (got <= 0) FAIL("wait did not reap the adopted child (%d, errno %d)", (int)got, errno);
	else if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) FAIL("B status 0x%x", st);

	puts(fails ? "FAIL" : "OK");
	return fails ? 1 : 0;
}
