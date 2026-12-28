/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A bind mount of /proc/PID/ns/KIND keeps the namespace after its last task has gone
 * (ip-netns(8), namespaces(7)): it opens, has the same number, and setns enters it.
 * The file goes back to an ordinary one with the mount. */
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

static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("FAIL %s: ", k->name); printf(__VA_ARGS__); printf(" (%s)\n", strerror(errno)); } } while (0)
struct kind { const char *name; int flag; };

static void one(const struct kind *k, const char *file)
{
	char src[64];
	struct stat st, own;
	int p[2];
	unsigned long ino = 0;
	snprintf(src, sizeof(src), "/proc/self/ns/%s", k->name);
	close(open(file, O_CREAT | O_RDWR, 0600));
	if (pipe(p)) return;
	pid_t c = fork();
	if (!c) {
		if (unshare(k->flag) || mount(src, file, NULL, MS_BIND, NULL) || stat(src, &st)) _exit(1);
		if (!strcmp(k->name, "uts") && sethostname("kept", 4)) _exit(2);
		ino = st.st_ino;
		_exit(write(p[1], &ino, sizeof(ino)) != sizeof(ino));
	}
	int s = -1;
	waitpid(c, &s, 0);
	close(p[1]);
	CHECK(s == 0, "the child ended with %x", s);
	CHECK(read(p[0], &ino, sizeof(ino)) == sizeof(ino), "no number");
	close(p[0]);
	CHECK(!stat(src, &own) && own.st_ino != ino, "the child had our namespace");
	CHECK(!stat(file, &st) && st.st_ino == ino, "the bound file is %lu, not %lu", (unsigned long)st.st_ino, ino);
	int fd = open(file, O_RDONLY);
	CHECK(fd >= 0, "the bound file does not open");
	c = fork();
	if (!c) {
		char h[65] = "";
		if (setns(fd, k->flag) || stat(src, &st) || st.st_ino != ino) _exit(1);
		if (!strcmp(k->name, "uts") && (gethostname(h, sizeof(h)) || strcmp(h, "kept"))) _exit(2);
		_exit(0);
	}
	waitpid(c, &s, 0);
	CHECK(s == 0, "setns into it: %x", s);
	close(fd);
	CHECK(!umount(file), "umount");
	CHECK(!stat(file, &st) && S_ISREG(st.st_mode) && !st.st_size, "no ordinary file below");
	CHECK(!unlink(file), "unlink");
}

int main(void)
{
	static const struct kind kinds[] = { { "net", CLONE_NEWNET }, { "uts", CLONE_NEWUTS },
	                                     { "ipc", CLONE_NEWIPC }, { "cgroup", CLONE_NEWCGROUP } };
	for (int r = 0; r < 20; r++)
		for (unsigned i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) one(&kinds[i], "/tmp/nsbind");
	if (!bad) printf("OK test_nsbind\n");
	return bad != 0;
}
