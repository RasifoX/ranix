/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What makes or removes a name says why its directory cannot be reached: ENOENT
 * when it is not there or a link to it leads nowhere, ENOTDIR below a file, ELOOP,
 * EACCES. xbps and libarchive make a missing directory on ENOENT only.
 * test_noparent [DIR] (/tmp). FAIL lines, then OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;

static int do_op(int op, const char *p)
{
	switch (op) {
	case 0: return symlink("x", p);
	case 1: return link("file", p);
	case 2: return mkdir(p, 0755);
	case 3: return mkfifo(p, 0644);
	case 4: return open(p, O_CREAT | O_WRONLY, 0644);
	case 5: return rename("file", p);
	case 6: return rename("dir", p);
	case 7: return unlink(p);
	case 8: return rmdir(p);
	case 9: return rename(p, "new");
	case 10: return symlinkat("x", AT_FDCWD, p);
	case 11: {
		struct sockaddr_un a = { .sun_family = AF_UNIX };
		snprintf(a.sun_path, sizeof a.sun_path, "%s", p);
		int s = socket(AF_UNIX, SOCK_STREAM, 0), r = bind(s, (struct sockaddr *)&a, sizeof a), e = errno;
		close(s);
		errno = e;
		return r;
	}
	}
	return 0;
}
#define OPS 12
static const char *name[OPS] = { "symlink", "link", "mkdir", "mkfifo", "open O_CREAT", "rename of a file to it",
	"rename of a directory to it", "unlink", "rmdir", "rename from it", "symlinkat", "bind" };

static void all(const char *p, int want)
{
	for (int i = 0; i < OPS; i++) {
		int r = do_op(i, p), e = errno;
		if (r != -1 || e != want) {
			printf("FAIL %s %s: %d %s, want %s\n", name[i], p, r, r == -1 ? strerror(e) : "", strerror(want));
			fails++;
		}
	}
}

int main(int argc, char **argv)
{
	char top[128];
	snprintf(top, sizeof top, "%s/noparent", argc > 1 ? argv[1] : "/tmp");
	umask(022);
	if (mkdir(top, 0755) || chdir(top)) { perror(top); return 1; }
	close(open("file", O_CREAT | O_WRONLY, 0644));
	mkdir("dir", 0755);
	mkdir("shut", 0700);
	mkdir("shut/in", 0755);
	symlink("nowhere", "dangling");
	symlink("loop", "loop");
	all("missing/x", ENOENT);
	all("missing/more/x", ENOENT);
	all("dir/missing/x", ENOENT);
	all("dangling/x", ENOENT);
	all("file/x", ENOTDIR);
	all("file/more/x", ENOTDIR);
	all("loop/x", ELOOP);
	fflush(stdout);
	pid_t p = geteuid() ? 0 : fork();
	if (!p) {
		fails = 0;
		if (!geteuid() && setresuid(65534, 65534, 65534)) _exit(1);
		if (!geteuid()) _exit(0);
		all("shut/in/x", EACCES);
		fflush(stdout);
		_exit(fails != 0);
	}
	int st = 1;
	waitpid(p, &st, 0);
	if (st) fails++;
	unlink("file"); unlink("dangling"); unlink("loop"); unlink("new");
	rmdir("shut/in"); rmdir("shut"); rmdir("dir");
	if (chdir("/") || rmdir(top)) { printf("FAIL left over: %s\n", strerror(errno)); fails++; }
	puts(fails ? "FAILED" : "OK");
	return fails != 0;
}
