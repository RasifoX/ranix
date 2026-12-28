/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* pivot_root(2) takes CAP_SYS_ADMIN in the user namespace that owns the caller's
 * mount namespace (user_namespaces(7)): EPERM with a user namespace alone, not with
 * a mount namespace made in it as well. FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>

static int ask(int flags)   /* the errno a user's pivot_root gives, 0 when it is done */
{
	int p[2], e = -1;
	if (pipe(p)) return -1;
	pid_t k = fork();
	if (k == 0) {
		if (setgid(65534) || setuid(65534) || unshare(flags)) e = -errno;
		else e = chdir("/tmp/pivotowner") || syscall(SYS_pivot_root, ".", ".") ? errno : 0;
		write(p[1], &e, sizeof e);
		_exit(0);
	}
	close(p[1]);
	if (read(p[0], &e, sizeof e) != sizeof e) e = -1;
	close(p[0]);
	waitpid(k, NULL, 0);
	return e;
}

int main(void)
{
	int fails = 0, e;
	mkdir("/tmp/pivotowner", 0777);
	if ((e = ask(CLONE_NEWUSER)) != EPERM) printf("FAIL user namespace alone: %d, not EPERM\n", e), fails++;
	if ((e = ask(CLONE_NEWUSER | CLONE_NEWNS)) < 0 || e == EPERM) printf("FAIL with a mount namespace: %d\n", e), fails++;
	rmdir("/tmp/pivotowner");
	puts(fails ? "FAIL" : "OK");
	return !!fails;
}
