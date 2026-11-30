// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* link(2) of a symbolic link links the link itself, as Linux: a new name for the
 * symlink, not for its target (linkat with AT_SYMLINK_FOLLOW does that). Ranix
 * said EINVAL, so `cp -al` of a tree with symlinks failed for every one of them
 * (Casper, 11-30). Checks it on DIR (default /tmp) and, if given, more DIRs:
 * the new name is a symlink with the same target, the old one still there, and
 * AT_SYMLINK_FOLLOW links the target instead. A dangling symlink links too. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int check(const char *dir)
{
	char t[256], s[256], h[256], h2[256], d[256], dh[256], buf[256];
	snprintf(t, sizeof t, "%s/linksym-t", dir);
	snprintf(s, sizeof s, "%s/linksym-s", dir);
	snprintf(h, sizeof h, "%s/linksym-h", dir);
	snprintf(h2, sizeof h2, "%s/linksym-h2", dir);
	snprintf(d, sizeof d, "%s/linksym-d", dir);
	snprintf(dh, sizeof dh, "%s/linksym-dh", dir);
	unlink(t); unlink(s); unlink(h); unlink(h2); unlink(d); unlink(dh);
	int fd = open(t, O_CREAT | O_WRONLY, 0644);
	if (fd < 0) { printf("FAIL %s: create target\n", dir); return 1; }
	close(fd);
	if (symlink("linksym-t", s)) { printf("FAIL %s: symlink errno %d\n", dir, errno); return 1; }
	if (link(s, h)) { printf("FAIL %s: link of a symlink errno %d\n", dir, errno); return 1; }
	struct stat a, b;
	if (lstat(h, &a) || !S_ISLNK(a.st_mode)) { printf("FAIL %s: the new name is not a symlink\n", dir); return 1; }
	if (lstat(s, &b) || a.st_ino != b.st_ino || b.st_nlink != 2) {
		printf("FAIL %s: not the same inode (ino %lu/%lu nlink %lu)\n", dir, (unsigned long)a.st_ino,
		       (unsigned long)b.st_ino, (unsigned long)b.st_nlink);
		return 1;
	}
	ssize_t n = readlink(h, buf, sizeof buf - 1);
	if (n < 0 || (buf[n] = 0, strcmp(buf, "linksym-t"))) { printf("FAIL %s: readlink of the new name\n", dir); return 1; }
	if (linkat(AT_FDCWD, s, AT_FDCWD, h2, AT_SYMLINK_FOLLOW)) { printf("FAIL %s: linkat FOLLOW errno %d\n", dir, errno); return 1; }
	struct stat c, tt;
	if (lstat(h2, &c) || S_ISLNK(c.st_mode) || stat(t, &tt) || c.st_ino != tt.st_ino) {
		printf("FAIL %s: FOLLOW did not link the target (new mode %o ino %lu, target ino %lu, link ino %lu)\n", dir,
		       (unsigned)c.st_mode, (unsigned long)c.st_ino, (unsigned long)tt.st_ino, (unsigned long)b.st_ino);
		return 1;
	}
	if (symlink("nowhere", d) || link(d, dh)) { printf("FAIL %s: link of a dangling symlink errno %d\n", dir, errno); return 1; }
	unlink(t); unlink(s); unlink(h); unlink(h2); unlink(d); unlink(dh);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc < 2) return check("/tmp") ? 1 : (puts("OK"), 0);
	for (int i = 1; i < argc; i++) if (check(argv[i])) return 1;
	puts("OK");
	return 0;
}
