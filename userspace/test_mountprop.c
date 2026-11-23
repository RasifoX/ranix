// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* mount(2) propagation changes, as unshare -m, systemd and container runtimes
 * make them: source and fstype NULL, flags MS_PRIVATE/SLAVE/SHARED/UNBINDABLE
 * (with MS_REC). Was EFAULT ("unshare: cannot change root filesystem
 * propagation: Bad address"). Checks, in a new mount namespace: each type
 * succeeds; two types at once and a type with MS_RDONLY are EINVAL; a missing
 * target is ENOENT; a tmpfs mounted after --make-rprivate stays out of the
 * parent namespace. Root only. Prints OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define D "/tmp/test_mountprop"

static int child(void)
{
	if (unshare(CLONE_NEWNS)) return 2;
	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL)) { printf("FAIL rprivate errno %d\n", errno); return 1; }
	unsigned long t[] = { MS_SLAVE, MS_SHARED, MS_UNBINDABLE, MS_PRIVATE };
	for (int i = 0; i < 4; i++)
		if (mount("none", "/", NULL, t[i], NULL)) { printf("FAIL type %lx errno %d\n", t[i], errno); return 1; }
	if (mount(NULL, "/", NULL, MS_PRIVATE | MS_SHARED, NULL) != -1 || errno != EINVAL) { puts("FAIL two types not EINVAL"); return 1; }
	if (mount(NULL, "/", NULL, MS_PRIVATE | MS_RDONLY, NULL) != -1 || errno != EINVAL) { puts("FAIL type+rdonly not EINVAL"); return 1; }
	if (mount(NULL, "/no/such/dir", NULL, MS_PRIVATE, NULL) != -1 || errno != ENOENT) { puts("FAIL missing target not ENOENT"); return 1; }
	if (mount("x", D, "tmpfs", 0, NULL)) { printf("FAIL tmpfs in child ns errno %d\n", errno); return 1; }
	if (mkdir(D "/only-child", 0755)) { puts("FAIL mkdir in child tmpfs"); return 1; }
	return 0;
}

int main(void)
{
	mkdir(D, 0755);
	pid_t c = fork();
	if (c == 0) _exit(child());
	int st; waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { if (WIFEXITED(st) && WEXITSTATUS(st) == 2) puts("FAIL unshare"); return 1; }
	struct stat sb;
	if (stat(D "/only-child", &sb) == 0) { puts("FAIL child's mount reached the parent"); return 1; }
	rmdir(D);
	puts("OK");
	return 0;
}
