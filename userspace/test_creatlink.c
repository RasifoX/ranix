/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* open(O_CREAT) of a name that is a link to nothing makes the file the link
 * names, where it names it (open(2)): a shell's > through a link, a log file
 * whose link is there before the file. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

static int bad;
static void open_as(const char *what, const char *path, int flags, int want, const char *made)
{
	struct stat st;
	int fd = open(path, flags, 0640), e = fd < 0 ? errno : 0;
	if (fd >= 0) close(fd);
	if (e != want) { bad = 1; printf("FAIL %s: %s, want %s\n", what, e ? strerror(e) : "opened", want ? strerror(want) : "opened"); }
	if (!made) return;
	if (lstat(made, &st) || !S_ISREG(st.st_mode)) { bad = 1; printf("FAIL %s: no file %s\n", what, made); }
	else if ((st.st_mode & 0777) != 0640) { bad = 1; printf("FAIL %s: mode %o\n", what, st.st_mode & 0777); }
	unlink(made);
}

int main(int argc, char **argv)
{
	const char *base = argc > 1 ? argv[1] : "/tmp";
	umask(022);
	if (chdir(base) || (mkdir("creatlink", 0755) && errno != EEXIST) || chdir("creatlink") || mkdir("sub", 0755) || mkdir("ro", 0755)) { perror("FAIL setup"); return 1; }
	char abs[256], two[300];
	snprintf(abs, sizeof abs, "%s/creatlink/sub/abs", base);
	snprintf(two, sizeof two, "%s/creatlink/one", base);
	if (symlink("beside", "one") || symlink("sub/below", "down") || symlink(abs, "absolute") || symlink(two, "chain") || symlink("../beside2", "sub/up") ||
	    symlink("missing/file", "nodir") || symlink("sub/", "slash") || symlink("sub/new/", "newslash") || symlink("loop", "loop") || symlink("ro/file", "readonly")) { perror("FAIL links"); return 1; }
	int W = O_WRONLY | O_CREAT;
	open_as("in the same directory", "one", W, 0, "beside");
	open_as("in another one", "down", W, 0, "sub/below");
	open_as("an absolute target", "absolute", W, 0, abs);
	open_as("a link to a link", "chain", W, 0, "beside");
	open_as("from inside a directory", "sub/up", W, 0, "beside2");
	open_as("for reading", "one", O_RDONLY | O_CREAT, 0, "beside");
	open_as("with O_TRUNC", "one", W | O_TRUNC, 0, "beside");
	open_as("O_EXCL", "one", W | O_EXCL, EEXIST, NULL);
	open_as("O_NOFOLLOW", "one", W | O_NOFOLLOW, ELOOP, NULL);
	open_as("without O_CREAT", "one", O_WRONLY, ENOENT, NULL);
	open_as("the target's directory is missing", "nodir", W, ENOENT, NULL);
	open_as("the target is a directory", "slash", W, EISDIR, NULL);
	open_as("the target ends in a slash", "newslash", W, EISDIR, NULL);
	open_as("a loop", "loop", W, ELOOP, NULL);
	if (geteuid() == 0 && mount("none", "ro", "tmpfs", MS_RDONLY, NULL) == 0) {
		open_as("on a read-only mount", "readonly", W, EROFS, NULL);
		umount("ro");
	}
	static const char *const links[] = { "one", "down", "absolute", "chain", "sub/up", "nodir", "slash", "newslash", "loop", "readonly" };
	for (unsigned i = 0; i < sizeof links / sizeof links[0]; i++) unlink(links[i]);
	rmdir("sub"); rmdir("ro"); if (chdir("..") == 0) rmdir("creatlink");
	puts(bad ? "FAIL" : "OK");
	return bad;
}
