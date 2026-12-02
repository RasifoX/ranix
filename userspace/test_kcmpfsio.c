// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* kcmp KCMP_FS (3) and KCMP_IO (5), as Linux: a child cloned with CLONE_FS has
 * its parent's root, cwd and umask (0), one without differs; a child cloned
 * with CLONE_IO has its parent's I/O context (0). Ranix knew neither (EINVAL:
 * LTP kcmp03). Without CLONE_IO Linux's answer depends on whether the parent
 * ever did I/O, so that case is not checked. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define KCMP_FS 3
#define KCMP_IO 5

static int hold[2];
static char stk[65536];
/* waits until the parent closes the pipe; a child that does not share the
 * parent's table holds a write end of its own, closed first */
static int child(void *a) { (void)a; char c; close(hold[1]); while (read(hold[0], &c, 1) > 0) { } return 0; }

static long cmp_with_child(int flags, int type)
{
	if (pipe(hold)) return -100;
	pid_t c = clone(child, stk + sizeof stk, flags | SIGCHLD, NULL);
	if (c < 0) return -101;
	long r = syscall(SYS_kcmp, getpid(), c, type, 0, 0);
	if (r < 0) r = -errno;
	close(hold[1]);
	close(hold[0]);
	waitpid(c, NULL, 0);
	return r;
}

int main(void)
{
	int bad = 0;
	long r;
	if ((r = cmp_with_child(CLONE_FS, KCMP_FS)) != 0) { printf("FAIL KCMP_FS with CLONE_FS: %ld, want 0\n", r); bad = 1; }
	if ((r = cmp_with_child(0, KCMP_FS)) != 1 && r != 2) { printf("FAIL KCMP_FS without CLONE_FS: %ld, want 1 or 2\n", r); bad = 1; }
	if ((r = cmp_with_child(CLONE_IO, KCMP_IO)) != 0) { printf("FAIL KCMP_IO with CLONE_IO: %ld, want 0\n", r); bad = 1; }
	if (!bad) puts("OK");
	return bad;
}
