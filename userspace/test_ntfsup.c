/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ".." on an NTFS volume goes up by the way there: from a directory just below a
 * bind's root to that root and out at the mountpoint, and at the task's root no
 * further. The volume, with a/b/c/d/e/f/g/h on it, is the disk named in NTFSDISK or
 * the first of /dev/vda, /dev/vdb; "skip" without one. OK, or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sched.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int bad;

/* path is the directory want */
static void is(const char *what, const char *path, const struct stat *want)
{
	struct stat s;
	if (stat(path, &s)) { printf("FAIL %s: %s: %s\n", what, path, strerror(errno)); bad = 1; }
	else if (s.st_ino != want->st_ino || s.st_dev != want->st_dev) {
		printf("FAIL %s: %s is inode %lu, not %lu\n", what, path, (unsigned long)s.st_ino, (unsigned long)want->st_ino); bad = 1;
	}
}

static int mounted(const char *dir)
{
	const char *env = getenv("NTFSDISK"), *disk[] = { env ? env : "/dev/vda", "/dev/vdb" }, *type[] = { "ntfs", "ntfs3" };
	char p[128];
	snprintf(p, sizeof p, "%s/a/b/c/d/e/f/g/h", dir);
	for (int i = 0; i < 4; i++) {
		if (mount(disk[i / 2], dir, type[i % 2], MS_RDONLY, NULL)) continue;
		if (!access(p, F_OK)) return 1;
		umount(dir);
	}
	return 0;
}

int main(void)
{
	char top[] = "/tmp/nupXXXXXX", v[64], m[64], p[256];
	struct stat top_st, a, b, c;
	if (!mkdtemp(top) || unshare(CLONE_NEWNS)) { printf("FAIL setup: %s\n", strerror(errno)); return 1; }
	mount("none", "/", NULL, MS_REC | MS_PRIVATE, NULL);
	snprintf(v, sizeof v, "%s/v", top); snprintf(m, sizeof m, "%s/m", top);
	mkdir(v, 0755); mkdir(m, 0755);
	if (!mounted(v)) { rmdir(v); rmdir(m); rmdir(top); puts("skip: no NTFS volume"); return 0; }
	stat(top, &top_st);
	snprintf(p, sizeof p, "%s/a", v); stat(p, &a);
	snprintf(p, sizeof p, "%s/a/b", v); stat(p, &b);
	snprintf(p, sizeof p, "%s/a/b/c", v); stat(p, &c);

	/* on the volume itself */
	snprintf(p, sizeof p, "%s/a/b/c/..", v); is("volume", p, &b);
	snprintf(p, sizeof p, "%s/a/b/c/../..", v); is("volume", p, &a);
	snprintf(p, sizeof p, "%s/a/b/c/d/e/f/g/h/../../../../../../..", v); is("volume, deep", p, &a);
	snprintf(p, sizeof p, "%s/a/../..", v); is("out of the volume", p, &top_st);

	/* a bind of a directory on it */
	snprintf(p, sizeof p, "%s/a/b", v);
	if (mount(p, m, NULL, MS_BIND, NULL)) { printf("FAIL bind: %s\n", strerror(errno)); bad = 1; }
	snprintf(p, sizeof p, "%s/c/..", m); is("bind", p, &b);
	snprintf(p, sizeof p, "%s/c/../..", m); is("bind", p, &top_st);
	snprintf(p, sizeof p, "%s/c/d/../../..", m); is("bind", p, &top_st);
	snprintf(p, sizeof p, "%s/c/d/e/f/g/h/../../../../../../..", m); is("bind, deep", p, &top_st);
	snprintf(p, sizeof p, "%s/c", m);
	if (!chdir(p)) { is("bind, from below", "..", &b); is("bind, from below", "../..", &top_st); }

	/* and the task's root there, by the volume and by the bind */
	for (int by = 0; by < 2; by++) {
		fflush(stdout);
		pid_t k = fork();
		if (!k) {
			bad = 0;
			snprintf(p, sizeof p, by ? "%s" : "%s/a/b", by ? m : v);
			if (chroot(p) || chdir("/")) { printf("FAIL chroot: %s\n", strerror(errno)); fflush(stdout); _exit(1); }
			is("root", "..", &b); is("root", "/..", &b); is("root", "c/..", &b); is("root", "c/../..", &b); is("root", "/c/../../..", &b);
			is("root, deep", "/c/d/e/f/g/h/../../../../../../../..", &b);
			if (chdir("c")) { printf("FAIL cd c: %s\n", strerror(errno)); bad = 1; }
			is("root, from below", "..", &b); is("root, from below", "../..", &b); is("root, from below", "../../c", &c);
			for (int i = 0; i < 4; i++) if (chdir("..")) bad = 1;
			is("root, step by step", ".", &b);
			int f = open("/c/d", O_PATH | O_DIRECTORY);
			struct stat s;
			if (f < 0 || fstatat(f, "../../..", &s, 0) || s.st_ino != b.st_ino) { printf("FAIL root, from a held one\n"); bad = 1; }
			fflush(stdout);
			_exit(bad);
		}
		int st = 1;
		waitpid(k, &st, 0);
		if (st) bad = 1;
	}
	chdir("/");
	umount(m); umount(v);
	rmdir(v); rmdir(m); rmdir(top);
	if (!bad) puts("OK");
	return bad;
}
