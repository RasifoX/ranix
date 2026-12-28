/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What pivot_root(2) refuses, by its man page: it moves mounts, so new_root is
 * the root of one, and neither it nor put_old is on the current root's (EBUSY);
 * put_old lies below new_root, the root itself is a mount's, and nothing shared
 * is moved (EINVAL); both are directories (ENOTDIR) that exist (ENOENT). Then
 * the calls that must go on working: put_old in new_root, pivot_root(".", "."),
 * and a tree bound onto itself. Each case runs in a mount namespace of its own,
 * chrooted to a tmpfs. Needs root. OK, or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define T "/tmp/pivrules"
static int bad;

static int tmp(const char *p) { mkdir(p, 0755); return mount("t", p, "tmpfs", 0, NULL); }

static int setup(void)
{
	if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL)) return -1;
	if (mount("t", T, "tmpfs", 0, NULL) || chroot(T) || chdir("/")) return -1;
	if (tmp("/new") || mkdir("/new/old", 0755) || mkdir("/plain", 0755) || mkdir("/plain/old", 0755)) return -1;
	if (tmp("/other") || mkdir("/other/old", 0755)) return -1;
	close(open("/new/file", O_CREAT | O_WRONLY, 0644));
	close(open("/file", O_CREAT | O_WRONLY, 0644));
	return 0;
}

enum { PLAIN, SHARED_NEW, SHARED_PARENT, SHARED_OLD, JAIL, BIND, DOT };

static void t(const char *what, int how, const char *new, const char *old, int exp)
{
	fflush(stdout);
	pid_t c = fork();
	if (c == 0) {
		if (setup()) _exit(250);
		if (how == SHARED_NEW && mount(NULL, "/new", NULL, MS_SHARED, NULL)) _exit(251);
		if (how == SHARED_PARENT && mount(NULL, "/", NULL, MS_SHARED, NULL)) _exit(251);
		if (how == SHARED_OLD && (mount("t", "/new/old", "tmpfs", 0, NULL) ||
		                          mount(NULL, "/new/old", NULL, MS_SHARED, NULL))) _exit(251);
		if (how == JAIL && (mkdir("/plain/new", 0755) || tmp("/plain/new") || mkdir("/plain/new/old", 0755) ||
		                    chroot("/plain") || chdir("/"))) _exit(251);
		if (how == BIND && mount("/plain", "/plain", NULL, MS_BIND, NULL)) _exit(251);
		if (how == DOT && chdir("/new")) _exit(251);
		if (syscall(SYS_pivot_root, new, old)) _exit(errno);
		_exit(access("/old", F_OK) ? 253 : 0);   /* new_root is "/" now */
	}
	int st = -1;
	waitpid(c, &st, 0);
	int got = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
	if (got == exp) return;
	printf("FAIL %s: %d (%s), expected %d\n", what, got, got < 200 ? strerror(got) : "step", exp);
	bad = 1;
}

int main(void)
{
	if (geteuid() != 0) { puts("OK (not root)"); return 0; }
	mkdir(T, 0755);
	t("new_root on the root's mount", PLAIN, "/plain", "/plain/old", EBUSY);
	t("new_root is the root", PLAIN, "/", "/", EBUSY);
	t("put_old on the root's mount", PLAIN, "/new", "/plain", EBUSY);
	t("put_old on another mount", PLAIN, "/new", "/other/old", EINVAL);
	t("new_root inside a mount, not its root", PLAIN, "/new/old", "/new/old", EINVAL);
	t("new_root is a file", PLAIN, "/file", "/new/old", ENOTDIR);
	t("put_old is a file", PLAIN, "/new", "/new/file", ENOTDIR);
	t("new_root missing", PLAIN, "/none", "/new/old", ENOENT);
	t("put_old missing", PLAIN, "/new", "/new/none", ENOENT);
	t("new_root shared", SHARED_NEW, "/new", "/new/old", EINVAL);
	t("new_root's parent shared", SHARED_PARENT, "/new", "/new/old", EINVAL);
	t("put_old shared", SHARED_OLD, "/new", "/new/old", EINVAL);
	t("the root is a chroot, no mount's", JAIL, "/new", "/new/old", EINVAL);
	t("put_old in new_root", PLAIN, "/new", "/new/old", 0);
	t("a tree bound onto itself", BIND, "/plain", "/plain/old", 0);
	t("pivot_root(\".\", \".\")", DOT, ".", ".", 0);
	rmdir(T);
	if (!bad) puts("OK");
	return bad;
}
