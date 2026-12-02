// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* setpgid on a child, in Linux's order: a child in another session (it ran
 * setsid) is EPERM, a child that has run exec is EACCES (Ranix said EPERM:
 * LTP setpgid03), a child that has not may be moved. The exec'd child is this
 * program again, through /proc/self/exe. OK. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

/* the child's part: say ready on wfd, then wait for rfd to reach its end */
static int wait_role(int rfd, int wfd)
{
	char c;
	if (write(wfd, "r", 1) != 1) return 1;
	close(wfd);
	while (read(rfd, &c, 1) > 0) { }
	return 0;
}

static pid_t spawn(int how, int hold[2], int ready[2])
{
	pid_t c = fork();
	if (c) return c;
	close(hold[1]);
	close(ready[0]);
	if (how == 1) {
		char r[16], w[16];
		snprintf(r, sizeof r, "%d", hold[0]);
		snprintf(w, sizeof w, "%d", ready[1]);
		execl("/proc/self/exe", "test_setpgidexec", "wait", r, w, (char *)NULL);
		_exit(127);
	}
	if (how == 2) setsid();
	_exit(wait_role(hold[0], ready[1]));
}

int main(int argc, char **argv)
{
	if (argc > 3 && !strcmp(argv[1], "wait")) return wait_role(atoi(argv[2]), atoi(argv[3]));
	int bad = 0;
	for (int how = 0; how < 3; how++) {
		int hold[2], ready[2];
		if (pipe(hold) || pipe(ready)) FAIL("pipe");
		pid_t c = spawn(how, hold, ready);
		close(hold[0]);
		close(ready[1]);
		char r;
		if (read(ready[0], &r, 1) != 1) FAIL("child %d never got ready", how);
		int ret = setpgid(c, c), e = errno;
		static const char *const what[] = { "plain child", "child that ran exec", "child in its own session" };
		int want = how == 0 ? 0 : how == 1 ? EACCES : EPERM;
		if (want ? (ret != -1 || e != want) : ret != 0) {
			printf("FAIL setpgid on a %s: %d errno %d, want %s%d\n", what[how], ret, ret ? e : 0, want ? "errno " : "", want);
			bad = 1;
		}
		close(hold[1]);
		close(ready[0]);
		waitpid(c, NULL, 0);
	}
	if (!bad) puts("OK");
	return bad;
}
