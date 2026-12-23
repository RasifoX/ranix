/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The calls that do not follow a final symlink still go through a mount that lies
 * on the name: lchown, utimensat, fchmodat2 and lsetxattr of a mount point change
 * the mounted root and leave the directory below alone, and of a link they change
 * the link itself, not what it leads to. chown -h of a mount point reported success
 * on Ranix and changed the directory nobody sees. Root only; works in a new
 * directory of /tmp. Prints OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <unistd.h>

#ifndef SYS_fchmodat2
#define SYS_fchmodat2 452
#endif
#define THEN 1000000000L

static int bad;

static void want(int ok, const char *what)
{
	if (ok) return;
	printf("FAIL %s (%s)\n", what, strerror(errno));
	bad = 1;
}

/* Everything that names p without following it, to owner 1000 + id, time THEN + id, mode */
static void change(const char *p, int id, int mode, const char *what)
{
	struct timespec t[2] = { { THEN + id, 0 }, { THEN + id, 0 } };
	char s[96];
	snprintf(s, sizeof s, "lchown of %s", what);
	want(!lchown(p, 1000 + id, 1000 + id), s);
	snprintf(s, sizeof s, "utimensat of %s", what);
	want(!utimensat(AT_FDCWD, p, t, AT_SYMLINK_NOFOLLOW), s);
	snprintf(s, sizeof s, "fchmodat2 of %s", what);
	long r = syscall(SYS_fchmodat2, AT_FDCWD, p, mode, AT_SYMLINK_NOFOLLOW);
	want(!r || errno == ENOSYS || (!mode && errno == EOPNOTSUPP), s);   /* new in Linux 6.6; a link has no mode */
	snprintf(s, sizeof s, "lsetxattr of %s", what);
	want(!lsetxattr(p, "trusted.lmount", "1", 1, 0), s);
}

static int changed(const struct stat *st, int id) { return st->st_uid == 1000u + id && st->st_gid == 1000u + id && st->st_mtime == THEN + id; }

int main(void)
{
	char d[] = "/tmp/lmount.XXXXXX", v[4];
	struct stat below, now, link, dir;
	if (!mkdtemp(d) || mount("none", d, "tmpfs", 0, NULL) || chdir(d) || mkdir("m", 0755) || mkdir("t", 0755) || symlink("t", "l")) { perror("FAIL setup"); return 1; }
	int covered = open("m", O_RDONLY | O_DIRECTORY);
	want(covered >= 0 && !fstat(covered, &below) && !mount("none", "m", "tmpfs", 0, "mode=755"), "mount");

	change("m", 7, 0711, "a mount point");
	want(!lstat("m", &now) && changed(&now, 7), "the mounted root did not change");
	want((now.st_mode & 0777) == 0711 || (now.st_mode & 0777) == 0755, "the mounted root's mode");
	want(lgetxattr("m", "trusted.lmount", v, sizeof v) == 1, "the mounted root has no attribute");
	want(!fstat(covered, &now) && now.st_uid == below.st_uid && now.st_mtime == below.st_mtime && now.st_mode == below.st_mode, "the directory below the mount changed");
	want(fgetxattr(covered, "trusted.lmount", v, sizeof v) < 0, "the directory below the mount has the attribute");
	close(covered);
	want(!umount("m"), "umount");

	change("l", 9, 0, "a link");
	want(!lstat("l", &link) && S_ISLNK(link.st_mode) && changed(&link, 9), "the link did not change");
	want(lgetxattr("l", "trusted.lmount", v, sizeof v) == 1, "the link has no attribute");
	want(!stat("t", &dir) && dir.st_uid == 0 && dir.st_mtime != THEN + 9, "what the link leads to changed");
	want(getxattr("t", "trusted.lmount", v, sizeof v) < 0, "what the link leads to has the attribute");
	want(readlink("l", v, sizeof v) == 1 && v[0] == 't', "readlink of the link");
	want(readlink("t", v, sizeof v) < 0 && errno == EINVAL, "readlink of a directory");
	want(!chdir("/") && !umount(d) && !rmdir(d), "cleanup");
	if (!bad) puts("OK");
	return bad;
}
