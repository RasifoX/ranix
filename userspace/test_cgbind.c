/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Bind mounts of names a filesystem makes afresh at each lookup: a cgroup's
 * files and directory, and /proc/PID's. Linux binds them as any other file:
 * the mount holds the object, so a read through it sees the cgroup's current
 * value and a write through it goes to the cgroup. In a private mount
 * namespace: memory.max onto a regular file by mount(MS_BIND) and by
 * open_tree(OPEN_TREE_CLONE) + move_mount, onto itself, the cgroup's
 * directory onto a directory, and /proc/PID/comm onto a file. Then systemd's
 * step for a sandboxed unit (MemoryPressureWatch): /sys/fs/cgroup bound
 * read-only, and the unit's memory.pressure bound over itself writable, which
 * mountinfo lists and which opens for writing while memory.max does not
 * (EROFS). After the umounts the cgroup goes with rmdir, and one made again
 * under that name binds afresh. Root. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef OPEN_TREE_CLONE
#define OPEN_TREE_CLONE 1
#endif
#ifndef MOVE_MOUNT_F_EMPTY_PATH
#define MOVE_MOUNT_F_EMPTY_PATH 0x4
#endif
#ifndef SYS_open_tree
#define SYS_open_tree 428
#endif
#ifndef SYS_move_mount
#define SYS_move_mount 429
#endif

#define M "/tmp/cgbind.cg"
#define F "/tmp/cgbind.f"
#define D "/tmp/cgbind.d"
static char C[128];
static int fails;

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); fflush(stdout); fails++; } while (0)

static int put(const char *p, const char *v)
{
	int fd = open(p, O_WRONLY);
	if (fd < 0) return -errno;
	int r = write(fd, v, strlen(v)) < 0 ? -errno : 0;
	close(fd);
	return r;
}

static int get(const char *p, char *b, size_t sz)
{
	int fd = open(p, O_RDONLY);
	if (fd < 0) return -errno;
	ssize_t n = read(fd, b, sz - 1);
	close(fd);
	if (n < 0) return -errno;
	b[n] = 0;
	return 0;
}

static void reads(const char *what, const char *p, const char *want)
{
	char b[256];
	int r = get(p, b, sizeof b);
	if (r) { FAIL("%s: read %s: %s", what, p, strerror(-r)); return; }
	if (strcmp(b, want)) FAIL("%s: %s reads \"%.*s\", want \"%.*s\"", what, p,
	                          (int)strcspn(b, "\n"), b, (int)strcspn(want, "\n"), want);
}

/* the bind at at shows the cgroup's memory.max, live both ways */
static void live(const char *what, const char *at)
{
	char cm[192];
	snprintf(cm, sizeof cm, "%s/memory.max", C);
	reads(what, at, "max\n");
	int r = put(at, "8M");
	if (r) FAIL("%s: write through the bind: %s", what, strerror(-r));
	reads(what, cm, "8388608\n");
	r = put(cm, "max");
	if (r) FAIL("%s: write memory.max: %s", what, strerror(-r));
	reads(what, at, "max\n");
}

static void bind_file(const char *src, const char *dst, const char *what)
{
	if (mount(src, dst, NULL, MS_BIND, NULL)) { FAIL("%s: mount(MS_BIND): %s", what, strerror(errno)); return; }
	live(what, dst);
	if (umount(dst)) FAIL("%s: umount: %s", what, strerror(errno));
}

static void tree_file(const char *src, const char *dst)
{
	int fd = syscall(SYS_open_tree, AT_FDCWD, src, OPEN_TREE_CLONE);
	if (fd < 0) { FAIL("open_tree(%s, CLONE): %s", src, strerror(errno)); return; }
	if (syscall(SYS_move_mount, fd, "", AT_FDCWD, dst, MOVE_MOUNT_F_EMPTY_PATH)) {
		FAIL("move_mount onto %s: %s", dst, strerror(errno));
		close(fd);
		return;
	}
	close(fd);
	live("open_tree+move_mount", dst);
	if (umount(dst)) FAIL("open_tree: umount: %s", strerror(errno));
}

static int in_mountinfo(const char *path)
{
	FILE *f = fopen("/proc/self/mountinfo", "r");
	char l[1024];
	int found = 0;
	size_t n = strlen(path);
	while (f && fgets(l, sizeof l, f)) {
		char *p = strchr(l, ' ');
		for (int i = 0; p && i < 3; i++) p = strchr(p + 1, ' ');   /* to the mount point */
		if (p && !strncmp(p + 1, path, n) && p[1 + n] == ' ') found = 1;
	}
	if (f) fclose(f);
	return found;
}

/* systemd's sandbox: the cgroup tree read-only, the unit's memory.pressure
 * bound over itself and made writable again */
static void systemd_step(void)
{
	char mp[192], mm[192];
	snprintf(mp, sizeof mp, "%s/memory.pressure", C);
	snprintf(mm, sizeof mm, "%s/memory.max", C);
	if (mount(M, M, NULL, MS_BIND | MS_REC, NULL) ||
	    mount(NULL, M, NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL)) {
		FAIL("bind the cgroup tree read-only: %s", strerror(errno));
		return;
	}
	if (mount(mp, mp, NULL, MS_BIND, NULL)) FAIL("bind memory.pressure over itself: %s", strerror(errno));
	else if (mount(NULL, mp, NULL, MS_BIND | MS_REMOUNT, NULL)) FAIL("remount memory.pressure rw: %s", strerror(errno));
	else {
		if (!in_mountinfo(mp)) FAIL("mountinfo lists no mount at %s", mp);
		int fd = open(mp, O_RDWR);
		if (fd < 0) FAIL("open memory.pressure O_RDWR under the read-only tree: %s", strerror(errno));
		else {
			char b[256];
			if (read(fd, b, sizeof b) <= 0 || strncmp(b, "some ", 5)) FAIL("memory.pressure through the bind reads no \"some\" line");
			close(fd);
		}
		fd = open(mm, O_WRONLY);
		if (fd >= 0 || errno != EROFS) FAIL("memory.max under the read-only tree: %s, want EROFS", fd >= 0 ? "opened" : strerror(errno));
		if (fd >= 0) close(fd);
		if (umount(mp)) FAIL("umount memory.pressure: %s", strerror(errno));
	}
	if (umount(M)) FAIL("umount the read-only tree: %s", strerror(errno));
}

static void proc_bind(void)
{
	char src[64], want[32], b[64];
	snprintf(src, sizeof src, "/proc/%d/comm", (int)getpid());
	int r = get(src, want, sizeof want);
	if (r) { FAIL("read %s: %s", src, strerror(-r)); return; }
	if (mount(src, F, NULL, MS_BIND, NULL)) { FAIL("bind %s: %s", src, strerror(errno)); return; }
	if (get(F, b, sizeof b) || strcmp(b, want)) FAIL("%s bound reads \"%s\", want \"%s\"", src, b, want);
	if (umount(F)) FAIL("umount %s: %s", src, strerror(errno));
}

int main(void)
{
	if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL)) {
		printf("FAIL private mount namespace: %s\n", strerror(errno));
		return 1;
	}
	mkdir(M, 0755);
	if (mount("none", M, "cgroup2", 0, NULL)) { printf("FAIL mount cgroup2: %s\n", strerror(errno)); return 1; }
	snprintf(C, sizeof C, M "/cgbind.%d", (int)getpid());
	if (mkdir(C, 0755)) { printf("FAIL mkdir %s: %s\n", C, strerror(errno)); umount(M); return 1; }
	int fd = open(F, O_CREAT | O_WRONLY | O_TRUNC, 0644);
	if (fd >= 0) close(fd);
	mkdir(D, 0755);

	char cm[192], dm[192];
	snprintf(cm, sizeof cm, "%s/memory.max", C);
	snprintf(dm, sizeof dm, D "/memory.max");
	bind_file(cm, F, "memory.max onto a file");
	bind_file(cm, cm, "memory.max onto itself");
	tree_file(cm, F);
	if (mount(C, D, NULL, MS_BIND, NULL)) FAIL("bind the cgroup's directory: %s", strerror(errno));
	else {
		live("the cgroup's directory", dm);
		if (umount(D)) FAIL("umount the directory bind: %s", strerror(errno));
	}
	systemd_step();
	proc_bind();

	if (rmdir(C)) FAIL("rmdir %s after the umounts: %s", C, strerror(errno));
	/* a cgroup of the same name again: a new one, bound afresh */
	if (mkdir(C, 0755)) FAIL("mkdir %s again: %s", C, strerror(errno));
	else {
		bind_file(cm, F, "memory.max of a new cgroup of that name");
		if (rmdir(C)) FAIL("rmdir %s again: %s", C, strerror(errno));
	}
	umount(M);
	rmdir(M);
	unlink(F);
	rmdir(D);
	printf("%s\n", fails ? "FAIL" : "OK");
	return fails != 0;
}
