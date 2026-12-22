/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A process group lives as long as any member has not been waited for, a leader
 * that has already ended among them. A shell relies on it: it makes the first
 * program of a pipeline the leader, and by the time the second joins the group
 * and gives it the terminal, the first may be done. The second then ended with
 * "can't set tty process group: No such process" and the pipeline printed
 * nothing, the more often the more CPUs there were. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf(" (%s)\n", strerror(errno)); fails++; } } while (0)

/* a group whose only member has ended and is not waited for yet */
static pid_t dead_leader(void)
{
	pid_t a = fork();
	if (a == 0) { setpgid(0, 0); _exit(0); }
	siginfo_t si;
	if (a < 0 || waitid(P_PID, (id_t)a, &si, WEXITED | WNOWAIT)) { perror("dead_leader"); exit(1); }
	return a;
}

/* fn in a child of the session under test; 0 or an errno */
static int in_child(int (*fn)(pid_t, int), pid_t g, int tty)
{
	pid_t c = fork();
	if (c == 0) { signal(SIGTTOU, SIG_IGN); _exit(fn(g, tty)); }
	int st = 0;
	if (c < 0 || waitpid(c, &st, 0) != c || !WIFEXITED(st)) return 255;
	return errno = WEXITSTATUS(st);
}

static int join(pid_t g, int tty)     { (void)tty; return setpgid(0, g) ? errno : getpgrp() == g ? 0 : 254; }
static int give_tty(pid_t g, int tty) { return tcsetpgrp(tty, g) ? errno : tcgetpgrp(tty) == g ? 0 : 254; }
static int both(pid_t g, int tty)     { int e = join(g, tty); return e ? e : give_tty(g, tty); }

static int session(int tty)
{
	if (setsid() < 0 || ioctl(tty, TIOCSCTTY, 0)) { perror("session"); return 1; }
	pid_t g = dead_leader();
	CHECK(getpgid(g) == g, "the ended leader has lost its group");
	CHECK(kill(-g, 0) == 0, "a signal to the group finds nobody");
	CHECK(kill(-g, SIGTERM) == 0, "SIGTERM to the group finds nobody");
	errno = 0;
	CHECK(getpriority(PRIO_PGRP, (id_t)g) != -1 || !errno, "the group has no priority");
	CHECK(in_child(give_tty, g, tty) == 0, "the terminal cannot be given to the group");
	CHECK(in_child(join, g, tty) == 0, "the group cannot be joined");
	CHECK(in_child(both, g, tty) == 0, "it cannot be joined and given the terminal, as a shell does");
	waitpid(g, NULL, 0);
	errno = 0;
	CHECK(in_child(join, g, tty) == EPERM, "a group that is gone can be joined");
	CHECK(in_child(give_tty, g, tty) == ESRCH, "a group that is gone can have the terminal");

	CHECK(kill(-g, 0) < 0 && errno == ESRCH, "a signal to a group that is gone finds somebody");

	/* nobody will wait for this one: the group goes when it ends */
	signal(SIGCHLD, SIG_IGN);
	pid_t n = fork();
	if (n == 0) { setpgid(0, 0); _exit(0); }
	waitpid(n, NULL, 0);
	CHECK(kill(-n, 0) < 0 && errno == ESRCH, "the group of a child that nobody waits for is still there");
	signal(SIGCHLD, SIG_DFL);

	/* the shell's own race, as it comes: leader and second member at once */
	int lost = 0;
	for (int i = 0; i < 300; i++) {
		pid_t a = fork();
		if (a == 0) { setpgid(0, 0); _exit(0); }
		setpgid(a, a);
		lost += in_child(both, a, tty) != 0;
		waitpid(a, NULL, 0);
	}
	errno = 0;
	CHECK(lost == 0, "%d of 300 second members could not join a group whose leader was ending", lost);
	return fails != 0;
}

int main(void)
{
	int m = posix_openpt(O_RDWR | O_NOCTTY);
	if (m < 0 || grantpt(m) || unlockpt(m)) { perror("pty"); return 1; }
	int s = open(ptsname(m), O_RDWR | O_NOCTTY);
	if (s < 0) { perror("pty slave"); return 1; }
	pid_t c = fork();
	if (c == 0) exit(session(s));
	int st = 1;
	waitpid(c, &st, 0);
	puts(st ? "FAIL" : "OK");
	return st != 0;
}
