// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* chroot leaves the working directory where it is: one inside the new root is
 * the same directory, named from there. Ranix moved every caller to "/". Root. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int in(const char *root, const char *cwd, const char *want)
{
	char b[4096];
	struct stat a, c;
	if (chdir(cwd) || stat(".", &a) || chroot(root)) { printf("FAIL setup %s %s: errno %d\n", root, cwd, errno); return 1; }
	if (!getcwd(b, sizeof b) || strcmp(b, want)) { printf("FAIL chroot %s in %s: cwd %s, want %s\n", root, cwd, b, want); return 1; }
	if (stat(".", &c) || a.st_ino != c.st_ino || a.st_dev != c.st_dev) { printf("FAIL chroot %s in %s: another directory\n", root, cwd); return 1; }
	return 0;
}

int main(void)
{
	static const char *const t[][3] = {
		{ "/tmp/ccwd/a", "/tmp/ccwd/a/b/c", "/b/c" },
		{ ".", "/tmp/ccwd/a", "/" },
		{ "..", "/tmp/ccwd/a/b", "/b" },
		{ "/tmp/ccwd/link", "/tmp/ccwd/a/b", "/b" },
		{ "/", "/tmp/ccwd/a", "/tmp/ccwd/a" },
	};
	int bad = 0;
	mkdir("/tmp/ccwd", 0755); mkdir("/tmp/ccwd/a", 0755); mkdir("/tmp/ccwd/a/b", 0755); mkdir("/tmp/ccwd/a/b/c", 0755);
	if (symlink("a", "/tmp/ccwd/link") && errno != EEXIST) bad = 1;
	for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) {
		pid_t p = fork();
		if (!p) { int r = in(t[i][0], t[i][1], t[i][2]); fflush(stdout); _exit(r); }
		int st;
		if (waitpid(p, &st, 0) != p || st) bad = 1;
	}
	unlink("/tmp/ccwd/link"); rmdir("/tmp/ccwd/a/b/c"); rmdir("/tmp/ccwd/a/b"); rmdir("/tmp/ccwd/a"); rmdir("/tmp/ccwd");
	puts(bad ? "FAIL" : "OK");
	return bad;
}
