// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* pipe() hands back two distinct, working fds every time, also right after a
 * child that shared the parent's fs (clone CLONE_FS) or nothing (fork) was
 * reaped: then the call may sleep and be rescheduled. On mips o32 pipe returns
 * the second fd in v1; Ranix wrote it into the task's saved context, which
 * after a sleep was the frame the task yielded from, so the program got 0 —
 * a pipe whose write end it never closed, a reader waiting for ever (LTP-style
 * test_kcmpfsio hung Malta). OK. */
#define _GNU_SOURCE
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

static char stk[65536];
static int hold[2];
/* the shape that hung: a child reading a pipe until the parent closes it */
static int reader(void *a) { (void)a; char c; alarm(10); close(hold[1]); while (read(hold[0], &c, 1) > 0) { } return 0; }

int main(void)
{
	alarm(20);   /* a write end left open hangs the reader: fail, not hang */
	for (int i = 0; i < 200; i++) {
		if (pipe(hold)) { printf("FAIL pipe %d\n", i); return 1; }
		if (hold[0] < 3 || hold[1] < 3 || hold[0] == hold[1]) { printf("FAIL round %d: fds %d %d\n", i, hold[0], hold[1]); return 1; }
		pid_t c = clone(reader, stk + sizeof stk, ((i & 1) ? CLONE_FS : 0) | SIGCHLD, NULL);
		if (c < 0) { printf("FAIL child %d\n", i); return 1; }
		char x = 'x';
		if (write(hold[1], &x, 1) != 1) { printf("FAIL round %d: write\n", i); return 1; }
		close(hold[1]);
		close(hold[0]);
		int st;
		if (waitpid(c, &st, 0) != c || !WIFEXITED(st)) { printf("FAIL round %d: child\n", i); return 1; }
	}
	puts("OK");
	return 0;
}
