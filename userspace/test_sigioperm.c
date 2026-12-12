/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The signal an O_ASYNC file sends (F_SETOWN, F_SETSIG) reaches a process only
 * if whoever set the owner may signal it, as Linux's sigio_perm: the setter's
 * uid or euid matches the target's uid or saved uid, or the setter's euid is
 * 0. Who caused the event (the writer) does not matter. Run as root; children
 * take uids 1000 and 2000. Checks:
 * - uid 1000 sets a uid 2000 process as owner with SIGKILL: it lives;
 * - the same, written by root: it still lives (the setter's uids count);
 * - a process group owner: each member is checked against the setter, so a
 *   uid 2000 group survives a write by root;
 * - uid 1000 owner with a uid 1000 target: delivered (killed);
 * - root setter, uid 1000 writer, uid 2000 target: delivered.
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int fails;
#define FAILF(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } while (0)

static void msleep(int ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
	while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {}
}

static void become(uid_t u)
{
	if (setresgid(u, u, u) || setresuid(u, u, u)) _exit(99);
}

/* a process of uid u that waits to be killed; leader of its own group if grp */
static pid_t victim(uid_t u, int grp)
{
	pid_t v = fork();
	if (v == 0) {
		if (grp) setpgid(0, 0);
		become(u);
		for (;;) pause();
	}
	if (grp) setpgid(v, v);
	msleep(50);
	return v;
}

/* 1: v was killed by SIGKILL, 0: still alive (then reaped here) */
static int killed(pid_t v)
{
	int st;
	msleep(300);
	pid_t r = waitpid(v, &st, WNOHANG);
	if (r == v) return WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL;
	kill(v, SIGKILL);
	waitpid(v, &st, 0);
	return 0;
}

/* set the owner of p[0] (owner > 0 pid, < 0 group) as uid setter_uid (-1:
 * root, here), with SIGKILL and O_ASYNC; then write one byte as uid writer_uid */
static void arm_and_write(int owner, int setter_uid, int writer_uid)
{
	int p[2];
	if (pipe(p)) { FAILF("pipe"); return; }
	pid_t s = fork();
	if (s == 0) {
		if (setter_uid >= 0) become((uid_t)setter_uid);
		if (fcntl(p[0], F_SETOWN, owner) != 0) _exit(1);
		if (fcntl(p[0], F_SETSIG, SIGKILL) != 0) _exit(2);
		if (fcntl(p[0], F_SETFL, fcntl(p[0], F_GETFL) | O_ASYNC) != 0) _exit(3);
		_exit(0);
	}
	int st;
	waitpid(s, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) FAILF("set owner (step %d)", WEXITSTATUS(st));
	pid_t w = fork();
	if (w == 0) {
		if (writer_uid >= 0) become((uid_t)writer_uid);
		_exit(write(p[1], "x", 1) == 1 ? 0 : 1);
	}
	waitpid(w, &st, 0);
	close(p[0]); close(p[1]);
}

int main(void)
{
	if (getuid() != 0) { puts("FAIL needs root"); return 1; }
	signal(SIGIO, SIG_IGN);
	pid_t v;

	v = victim(2000, 0);
	arm_and_write(v, 1000, 1000);
	if (killed(v)) FAILF("uid 1000's F_SETOWN killed a uid 2000 process");

	v = victim(2000, 0);
	arm_and_write(v, 1000, -1);
	if (killed(v)) FAILF("uid 1000's F_SETOWN killed a uid 2000 process on root's write");

	v = victim(2000, 1);
	arm_and_write(-v, 1000, -1);
	if (killed(v)) FAILF("uid 1000's group F_SETOWN killed a uid 2000 group on root's write");

	v = victim(1000, 0);
	arm_and_write(v, 1000, 1000);
	if (!killed(v)) FAILF("uid 1000's F_SETOWN did not reach its own uid");

	v = victim(1000, 1);
	arm_and_write(-v, 1000, 2000);
	if (!killed(v)) FAILF("uid 1000's group F_SETOWN did not reach its own uid on uid 2000's write");

	v = victim(2000, 0);
	arm_and_write(v, -1, 1000);
	if (!killed(v)) FAILF("root's F_SETOWN did not reach uid 2000");

	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
