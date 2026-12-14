/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A mount made inside a recursive bind of a tree covers the bind's copy of the
 * directory only, not the tree itself, as systemd's service sandbox needs:
 * it binds "/" onto /run/systemd/mount-rootfs, mounts a private tmpfs on
 * <copy>/run/credentials through an O_PATH fd, binds the unit's own directory
 * from the real /run/credentials into it, then moves the copy onto "/" and
 * chroots there. Here the tree is a tmpfs at /tmp/bctx and the copy its
 * "stage" directory. Root. FAIL lines, then OK or FAILED n. */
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

static int fails;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL %s (errno %d)\n", what, errno); fails++; } } while (0)

static int exists(const char *p) { struct stat st; return stat(p, &st) == 0; }

static int put(const char *p)
{
	int fd = open(p, O_CREAT | O_WRONLY | O_TRUNC, 0600);
	if (fd < 0) return -1;
	close(fd);
	return 0;
}

/* the sandbox end: move the copy onto "/" and live in it, in a child */
static int moved_root(void)
{
	pid_t pid = fork();
	if (pid == 0) {
		if (chdir("/tmp/bctx/stage") || mount("/tmp/bctx/stage", "/", NULL, MS_MOVE, NULL) || chroot("."))
			_exit(10);
		if (chdir("/")) _exit(11);
		if (!exists("/a/cred/svc/x")) _exit(12);   /* the unit's own directory, bound in */
		if (exists("/a/cred/other")) _exit(13);     /* the rest stays hidden under the tmpfs */
		_exit(0);
	}
	int st = 0;
	waitpid(pid, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : 99;
}

int main(void)
{
	if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL)) {
		printf("FAIL unshare (errno %d)\nFAILED 1\n", errno);
		return 1;
	}
	mkdir("/tmp/bctx", 0755);
	CHECK(mount("t", "/tmp/bctx", "tmpfs", 0, "mode=0755") == 0, "tmpfs");
	mkdir("/tmp/bctx/a", 0755);
	mkdir("/tmp/bctx/a/cred", 0755);
	mkdir("/tmp/bctx/a/cred/svc", 0700);
	mkdir("/tmp/bctx/stage", 0755);
	CHECK(put("/tmp/bctx/a/cred/svc/x") == 0 && put("/tmp/bctx/a/cred/other") == 0, "files");
	CHECK(mount("/tmp/bctx", "/tmp/bctx/stage", NULL, MS_BIND | MS_REC, NULL) == 0, "rbind");
	CHECK(exists("/tmp/bctx/stage/a/cred/svc/x"), "the copy shows the tree");

	/* through an O_PATH fd, as systemd mounts */
	int fd = open("/tmp/bctx/stage/a/cred", O_PATH | O_DIRECTORY | O_CLOEXEC);
	char via[64];
	snprintf(via, sizeof via, "/proc/self/fd/%d", fd);
	CHECK(fd >= 0 && mount("tmpfs", via, "tmpfs", MS_NOSUID, "mode=0755") == 0, "tmpfs on the copy");
	close(fd);
	CHECK(!exists("/tmp/bctx/stage/a/cred/svc"), "the copy's directory is covered");
	CHECK(exists("/tmp/bctx/a/cred/svc/x"), "the tree's own directory is not");
	CHECK(exists("/tmp/bctx/a/cred/other"), "nor anything else in it");

	CHECK(mkdir("/tmp/bctx/stage/a/cred/svc", 0700) == 0, "mkdir in the private tmpfs");
	CHECK(mount("/tmp/bctx/a/cred/svc", "/tmp/bctx/stage/a/cred/svc", NULL, MS_BIND, NULL) == 0,
	      "bind the unit's directory in");
	CHECK(exists("/tmp/bctx/stage/a/cred/svc/x"), "the copy reaches it");
	CHECK(!exists("/tmp/bctx/stage/a/cred/other"), "and only it");

	int r = moved_root();
	if (r) { printf("FAIL moved root: step %d\n", r); fails++; }

	umount2("/tmp/bctx/stage", MNT_DETACH);
	umount2("/tmp/bctx", MNT_DETACH);
	if (fails) { printf("FAILED %d\n", fails); return 1; }
	puts("OK");
	return 0;
}
