/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What is mounted in a tree shows through a bind of it made with MS_REC only: a
 * plain bind shows the directories under those mounts, and what is mounted
 * through it, or reaches it from a shared source. mount(2) and open_tree(2), by
 * path, by cwd and by directory fd; mountinfo's parents. Root. FAIL lines, then
 * OK or FAILED n. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef SYS_open_tree
#define SYS_open_tree  428
#define SYS_move_mount 429
#endif
#define T "/tmp/bindalone"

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

/* the ID or (parent) the parent's ID of the newest mount at path */
static int minfo(const char *path, int parent)
{
	char line[1024], at[256];
	int id, up, got = -1;
	FILE *f = fopen("/proc/self/mountinfo", "r");
	while (f && fgets(line, sizeof line, f))
		if (sscanf(line, "%d %d %*s %*s %255s", &id, &up, at) == 3 && !strcmp(at, path)) got = parent ? up : id;
	if (f) fclose(f);
	return got;
}

static int attach_clone(int rec)
{
	int fd = syscall(SYS_open_tree, AT_FDCWD, T "/src", 1 /* CLONE */ | (rec ? 0x8000 : 0));
	int r = fd < 0 ? -1 : syscall(SYS_move_mount, fd, "", AT_FDCWD, T "/c", 4 /* F_EMPTY_PATH */);
	if (fd >= 0) close(fd);
	return r;
}

int main(void)
{
	if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL)) {
		printf("FAIL unshare (errno %d)\nFAILED 1\n", errno);
		return 1;
	}
	mkdir(T, 0755);
	CHECK(mount("t", T, "tmpfs", 0, NULL) == 0, "tmpfs");
	mkdir(T "/src", 0755);
	CHECK(mount("t", T "/src", "tmpfs", 0, NULL) == 0, "the tree");
	mkdir(T "/src/run", 0755);
	mkdir(T "/src/late", 0755);
	mkdir(T "/a", 0755);
	mkdir(T "/r", 0755);
	mkdir(T "/c", 0755);
	put(T "/src/run/under");
	CHECK(mount("t", T "/src/run", "tmpfs", 0, NULL) == 0, "a mount in the tree");
	put(T "/src/run/over");
	mkdir(T "/src/run/deep", 0755);

	CHECK(mount(T "/src", T "/a", NULL, MS_BIND, NULL) == 0, "bind");
	CHECK(mount(T "/src", T "/r", NULL, MS_BIND | MS_REC, NULL) == 0, "rbind");
	CHECK(exists(T "/a/run/under") && !exists(T "/a/run/over"), "a bind shows what is under the mount");
	CHECK(exists(T "/r/run/over") && !exists(T "/r/run/under"), "a recursive bind shows the mount");
	CHECK(exists(T "/src/run/over") && !exists(T "/src/run/under"), "the tree itself is as it was");

	int d = open(T "/a", O_RDONLY | O_DIRECTORY);
	CHECK(faccessat(d, "run/under", F_OK, 0) == 0, "by a directory fd");
	int e = openat(d, "run", O_RDONLY | O_DIRECTORY);
	CHECK(faccessat(e, "under", F_OK, 0) == 0 && faccessat(e, "../run/under", F_OK, 0) == 0, "by an fd of the directory");
	CHECK(chdir(T "/a") == 0 && exists("run/under") && chdir("run") == 0 && exists("under") &&
	      exists("../run/under"), "by the cwd");
	CHECK(chdir("/") == 0, "chdir /");
	close(e);
	close(d);

	/* what a boot script does to the root: empties the directory under a mount */
	CHECK(unlink(T "/a/run/under") == 0 && unlink(T "/a/run/over") == -1 && exists(T "/src/run/over"),
	      "a removal under the mount leaves the mount alone");

	/* later mounts: in the private tree, and through the bind */
	CHECK(mount("t", T "/src/late", "tmpfs", 0, NULL) == 0 && put(T "/src/late/x") == 0, "a later mount");
	CHECK(!exists(T "/a/late/x"), "does not show in the bind");
	CHECK(minfo(T "/src/late", 1) == minfo(T "/src", 0), "its parent is the tree's mount");
	CHECK(mount("t", T "/a/run", "tmpfs", 0, NULL) == 0 && put(T "/a/run/mine") == 0, "a mount through the bind");
	CHECK(exists(T "/a/run/mine") && !exists(T "/src/run/mine"), "shows there only");
	CHECK(minfo(T "/a/run", 1) == minfo(T "/a", 0), "its parent is the bind");
	CHECK(umount(T "/a/run") == 0 && !exists(T "/a/run/mine") && exists(T "/src/run/over"), "and goes from there only");
	CHECK(umount(T "/src/late") == 0, "umount in the tree");
	CHECK(umount(T "/a") == 0, "umount of the bind");
	CHECK(umount2(T "/r", MNT_DETACH) == 0, "umount of the recursive one");

	/* the same with open_tree */
	CHECK(attach_clone(0) == 0, "open_tree, move_mount");
	CHECK(exists(T "/c/run") && !exists(T "/c/run/over"), "a clone shows what is under the mount");
	CHECK(umount(T "/c") == 0, "umount of the clone");
	CHECK(attach_clone(1) == 0, "open_tree AT_RECURSIVE");
	CHECK(exists(T "/c/run/over"), "a recursive clone shows the mount");
	CHECK(umount2(T "/c", MNT_DETACH) == 0, "umount of the recursive clone");

	/* a shared tree: a later mount reaches the bind, an earlier one does not */
	CHECK(mount(NULL, T "/src", NULL, MS_SHARED, NULL) == 0, "shared");
	CHECK(mount(T "/src", T "/a", NULL, MS_BIND, NULL) == 0, "bind of the shared tree");
	CHECK(!exists(T "/a/run/over"), "the earlier mount does not show");
	CHECK(mount("t", T "/src/late", "tmpfs", 0, NULL) == 0 && put(T "/src/late/x") == 0, "a later mount, shared");
	CHECK(exists(T "/a/late/x"), "reaches the bind");
	CHECK(umount(T "/src/late") == 0 && !exists(T "/a/late/x") && exists(T "/a/late"), "and its umount too");
	CHECK(umount(T "/a") == 0, "umount of the bind of the shared tree");

	/* a tree with mounts of its own moved into a bind keeps them */
	mkdir(T "/m", 0755);
	CHECK(mount(NULL, T "/src", NULL, MS_PRIVATE, NULL) == 0, "private");
	CHECK(mount("t", T "/m", "tmpfs", 0, NULL) == 0 && mkdir(T "/m/n", 0755) == 0 &&
	      mount("t", T "/m/n", "tmpfs", 0, NULL) == 0 && put(T "/m/n/x") == 0, "two mounts, one in the other");
	CHECK(mount(T "/src", T "/a", NULL, MS_BIND, NULL) == 0 &&
	      mount(T "/m", T "/a/late", NULL, MS_MOVE, NULL) == 0, "moved into the bind");
	CHECK(exists(T "/a/late/n/x") && !exists(T "/src/late/n"), "both show there");

	umount2(T, MNT_DETACH);
	rmdir(T);
	if (fails) { printf("FAILED %d\n", fails); return 1; }
	puts("OK");
	return 0;
}
