/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A directory renamed through another bind while a task is in it: where it now lies
 * outside the bind it was reached through there is no way up from it (ENOENT on Linux,
 * ".." may stay as well), and where it lies inside the way up is the new one. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define W "/tmp/bindmoved"
static const char *const dirs[] = { "", "/host", "/host/data", "/host/data/sub", "/host/data/sub/x", "/host/data/sub/x/y",
                                    "/host/data/sub/z", "/jail", "/jail/v", "/jail/w" };
enum { DIRS = sizeof dirs / sizeof dirs[0] };
static struct stat seen[DIRS];
static int bad;

static void need(const char *what, int r)
{
	if (!r) return;
	printf("FAIL: %s: %s\n", what, strerror(errno));
	bad = 1;
}

static const char *name_of(int at, const char *path)
{
	struct stat st;
	if (fstatat(at, path, &st, 0)) return "none";
	for (int i = 0; i < DIRS; i++)
		if (seen[i].st_dev == st.st_dev && seen[i].st_ino == st.st_ino) return i ? strrchr(dirs[i], '/') + 1 : "top";
	return "elsewhere";
}

/* four steps up, by the cwd, a descriptor and a path; want: the names met, "-" for a
 * place from which there is no way up */
static void climb(const char *what, const char *const want[4])
{
	static const char *const how[] = { "cwd", "descriptor", "path" };
	int fd = open(".", O_PATH | O_DIRECTORY), start = open(".", O_PATH | O_DIRECTORY);
	char path[40] = ".";
	for (int i = 0; i < 4; i++) {
		int up = openat(fd, "..", O_PATH | O_DIRECTORY);
		const char *was = name_of(fd, "."), *got[3];
		strcat(path, "/..");
		got[2] = name_of(start, path);
		got[1] = up < 0 ? "none" : name_of(up, ".");
		got[0] = chdir("..") ? "none" : name_of(AT_FDCWD, ".");
		for (int h = 0; h < 3; h++) {
			if (want[i][0] == '-' ? !strcmp(got[h], "none") || !strcmp(got[h], was) : !strcmp(got[h], want[i])) continue;
			printf("FAIL: %s, step %d by %s: %s, not %s\n", what, i + 1, how[h], got[h], want[i][0] == '-' ? "to stay" : want[i]);
			bad = 1;
		}
		if (up < 0) break;
		close(fd);
		fd = up;
	}
	close(fd);
	need("back", fchdir(start));
	close(start);
}

static void moves(void)
{
	static const char *const up[] = { "sub", "jail", "jail", "jail" }, *const none[] = { "-", "-", "-", "-" };
	static const char *const beside[] = { "z", "sub", "jail", "jail" };
	need("unshare", unshare(CLONE_NEWNS));
	mount(NULL, "/", NULL, MS_PRIVATE | MS_REC, NULL);
	need("tmpfs", mount("w", W, "tmpfs", 0, NULL));
	for (int i = 0; i < DIRS; i++) {
		char p[80];
		snprintf(p, sizeof p, W "%s", dirs[i]);
		need(p, (i && mkdir(p, 0755)) || stat(p, &seen[i]));
	}
	need("binds", mount(W "/host/data", W "/jail/v", NULL, MS_BIND, NULL) || mount(W "/host/data/sub", W "/jail/w", NULL, MS_BIND, NULL));
	need("chroot", chroot(W "/jail") || chdir("/w/x"));
	climb("where it was", up);
	need("rename", rename("/v/sub/x", "/v/x"));
	climb("out of the bind", none);
	need("chdir", chdir("y"));
	climb("below one that went out of the bind", none);
	need("rename", rename("/v/x/y", "/v/sub/z/y"));
	climb("into another directory of the bind", beside);
	need("rename", rename("/v/x", "/v/sub/x") || chdir("/w/x"));
	climb("back in the bind", up);
}

int main(void)
{
	int s;
	mkdir(W, 0755);
	fflush(stdout);
	pid_t p = fork();
	if (!p) { moves(); fflush(stdout); _exit(bad); }
	waitpid(p, &s, 0);
	rmdir(W);
	puts(s ? "bindmoved FAIL" : "bindmoved OK");
	return s != 0;
}
