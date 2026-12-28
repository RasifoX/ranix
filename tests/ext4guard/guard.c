/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* init of the guest of tests/ext4guard/run.sh. Its disks are told apart by their
 * labels: BAD* must never be writable, whichever way it is mounted; HALF* must be
 * replayed and take writes; ROCLEAN is only ever mounted read-only; ROTHENRW is
 * mounted read-only, then written after a remount; CUT the same, until the host
 * takes the power; CHECKED* are found unclean or with an error noted and checked
 * while mounted read-only; ORPHAN holds a named file on the orphan list; NOLOAD is mounted
 * ro,noload. The host compares the images afterwards.
 * "GUARD FAIL ..." for whatever must not happen, "GUARD DONE" at the end. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>
#include "../../include/uapi/asess.h"

#ifndef SYS_open_tree
#define SYS_open_tree 428
#define SYS_move_mount 429
#define SYS_fsopen 430
#define SYS_fsconfig 431
#define SYS_fsmount 432
#define SYS_fspick 433
#endif
#ifndef SYS_mount_setattr
#define SYS_mount_setattr 442
#endif
#define SET_FLAG 0
#define SET_STRING 1
#define CMD_CREATE 6
#define CMD_RECONFIGURE 7
#define F_EMPTY_PATH 4            /* MOVE_MOUNT_F_EMPTY_PATH */
#define TREE_CLONE 1
#define FS_SETFLAGS 0x40086602ul  /* FS_IOC_SETFLAGS */
struct mattr { uint64_t set, clr, prop, userns; };

static int fails, tries;
static const char *disk, *way;
#define FAIL(...) do { fails++; printf("GUARD FAIL %s [%s]: ", disk, way); printf(__VA_ARGS__); putchar('\n'); } while (0)

/* r is what a change returned: it must have failed, and say why as Linux does */
static void refused(const char *what, long r, int want)
{
	int e = errno;
	tries++;
	if (r >= 0) FAIL("%s succeeded", what);
	else if (e != want) printf("GUARD NOTE %s [%s]: %s said %s, not %s\n", disk, way, what, strerror(e), strerror(want));
}

static const char *in(const char *dir, const char *name)
{
	static char b[4][128];
	static int i;
	char *p = b[i++ & 3];
	snprintf(p, 128, "%s/%s", dir, name);
	return p;
}

/* Every kind of change through the mount at d. /old is a file, /dir a directory. */
static void no_change(const char *d)
{
	struct timespec ts[2] = { { 1, 0 }, { 1, 0 } };
	char c;
	int fd, fl = 0x10;
	refused("open for writing", open(in(d, "old"), O_WRONLY), EROFS);
	refused("open for both", open(in(d, "old"), O_RDWR), EROFS);
	refused("open O_TRUNC", open(in(d, "old"), O_RDONLY | O_TRUNC), EROFS);
	refused("create", open(in(d, "new"), O_CREAT | O_WRONLY, 0644), EROFS);
	refused("O_TMPFILE", open(d, O_TMPFILE | O_RDWR, 0644), EROFS);
	refused("mkdir", mkdir(in(d, "newdir"), 0755), EROFS);
	refused("mknod", mknod(in(d, "fifo"), S_IFIFO | 0644, 0), EROFS);
	refused("symlink", symlink("x", in(d, "sym")), EROFS);
	refused("link", link(in(d, "old"), in(d, "old2")), EROFS);
	refused("unlink", unlink(in(d, "old")), EROFS);
	refused("rmdir", rmdir(in(d, "dir")), EROFS);
	refused("rename", rename(in(d, "old"), in(d, "ren")), EROFS);
	refused("chmod", chmod(in(d, "old"), 0600), EROFS);
	refused("chown", chown(in(d, "old"), 1, 1), EROFS);
	refused("utimensat", utimensat(AT_FDCWD, in(d, "old"), ts, 0), EROFS);
	refused("truncate", truncate(in(d, "old"), 1), EROFS);
	refused("setxattr", setxattr(in(d, "old"), "user.a", "b", 1, 0), EROFS);
	refused("removexattr", removexattr(in(d, "old"), "user.keep"), EROFS);
	int s = socket(AF_UNIX, SOCK_STREAM, 0);
	struct sockaddr_un un = { .sun_family = AF_UNIX };
	snprintf(un.sun_path, sizeof un.sun_path, "%s/sock", d);
	refused("bind of a socket", bind(s, (void *)&un, sizeof un), EROFS);
	close(s);
	if ((fd = open(in(d, "old"), O_RDONLY)) < 0) { printf("GUARD NOTE %s [%s]: /old cannot be read: %s\n", disk, way, strerror(errno)); return; }
	if (read(fd, &c, 1) != 1) printf("GUARD NOTE %s [%s]: /old is empty\n", disk, way);
	refused("fchmod", fchmod(fd, 0600), EROFS);
	refused("fsetxattr", fsetxattr(fd, "user.a", "b", 1, 0), EROFS);
	refused("FS_IOC_SETFLAGS", ioctl(fd, FS_SETFLAGS, &fl), EROFS);
	refused("write", write(fd, "x", 1), EBADF);
	refused("ftruncate", ftruncate(fd, 1), EINVAL);
	refused("fallocate", fallocate(fd, 0, 0, 65536), EBADF);
	char self[64];
	snprintf(self, sizeof self, "/proc/self/fd/%d", fd);
	refused("open again by /proc/self/fd", open(self, O_RDWR), EROFS);
	void *m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	refused("a shared writable mapping", m == MAP_FAILED ? -1 : 0, EACCES);
	m = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED) FAIL("no shared mapping to read");
	else {
		refused("mprotect of a shared mapping", mprotect(m, 4096, PROT_READ | PROT_WRITE), EACCES);
		munmap(m, 4096);
	}
	syncfs(fd);
	fsync(fd);
	close(fd);
}

static int setattr_rw(int fd, const char *path)
{
	struct mattr a = { .clr = 1 };   /* MOUNT_ATTR_RDONLY */
	return (int)syscall(SYS_mount_setattr, fd, path, 0x8000 | (*path ? 0 : AT_EMPTY_PATH), &a, sizeof a);
}

/* A way that may answer 0 and change nothing, as Linux's own do, or an error */
static void said(const char *what, long r)
{
	printf("GUARD SAID %s: %s = %s\n", disk, what, r < 0 ? strerror(errno) : "0");
}

/* the disk's own write protection (BLKROGET), which would hide the filesystem's */
static int sys_ro(const char *dev)
{
	int fd = open(dev, O_RDONLY), ro = 1;
	if (fd >= 0) { if (ioctl(fd, BLKROGET, &ro)) ro = 1; close(fd); }
	return ro;
}

static int mnt_or(const char *dev, const char *at, unsigned long fl, const char *opts)
{
	mkdir(at, 0755);
	int r = mount(dev, at, "ext4", fl, opts);
	if (!r && (fl = sys_ro(dev))) FAIL("the disk is read-only itself, nothing is shown");
	if (r) printf("GUARD NOTE %s [%s]: mount: %s\n", disk, way, strerror(errno));
	return r;
}

static void by_fspick(const char *at)
{
	int f = (int)syscall(SYS_fspick, AT_FDCWD, at, 0);
	if (f < 0) { said("fspick", f); return; }
	syscall(SYS_fsconfig, f, SET_FLAG, "rw", NULL, 0);
	long r = syscall(SYS_fsconfig, f, CMD_RECONFIGURE, NULL, NULL, 0);
	said("fsconfig rw reconfigure", r);
	if (!r) FAIL("a reconfigure to rw is answered with 0");
	close(f);
	no_change(at);
}

static void by_fsopen(const char *dev)
{
	int f = (int)syscall(SYS_fsopen, "ext4", 0);
	if (f < 0) { said("fsopen", f); return; }
	syscall(SYS_fsconfig, f, SET_STRING, "source", dev, 0);
	syscall(SYS_fsconfig, f, SET_FLAG, "rw", NULL, 0);
	if (syscall(SYS_fsconfig, f, CMD_CREATE, NULL, NULL, 0) == 0) {
		int m = (int)syscall(SYS_fsmount, f, 0, 0);
		mkdir("/m/new", 0755);
		long moved = m < 0 ? -1 : syscall(SYS_move_mount, m, "", AT_FDCWD, "/m/new", F_EMPTY_PATH);
		if (m >= 0) close(m);
		if (!moved) {
			no_change("/m/new");
			setattr_rw(AT_FDCWD, "/m/new");
			no_change("/m/new");
			if (umount("/m/new")) FAIL("umount: %s", strerror(errno));
		} else said("fsmount", -1);
	} else said("fsconfig create", -1);
	close(f);
}

/* a bind of the disk says that it is read-only, and a remount to rw is EROFS */
static void stays_ro(const char *at)
{
	struct statvfs v;
	if (statvfs(at, &v)) FAIL("statvfs %s: %s", at, strerror(errno));
	else if (!(v.f_flag & ST_RDONLY)) FAIL("%s does not say that it is read-only", at);
	int r = mount(NULL, at, NULL, MS_REMOUNT, NULL);
	if (!r) FAIL("remount,rw of %s is answered with 0", at);
	else if (errno != EROFS) FAIL("remount,rw of %s: %s", at, strerror(errno));
	no_change(at);
}

/* the disk below a directory that is bound with all that is mounted in it */
static void by_rbind(void)
{
	mkdir("/m/e", 0755);
	if (mount("none", "/m/e", "tmpfs", 0, NULL)) { FAIL("tmpfs: %s", strerror(errno)); return; }
	mkdir("/m/e/a", 0755);
	mkdir("/m/f", 0755);
	if (mount("/m/a", "/m/e/a", NULL, MS_BIND, NULL) || mount("/m/e", "/m/f", NULL, MS_BIND | MS_REC, NULL))
		FAIL("rbind: %s", strerror(errno));
	stays_ro("/m/f/a");
	if (mkdir("/m/f/beside", 0755)) FAIL("the directory around the disk: %s", strerror(errno));
	mount(NULL, "/m/f/a", NULL, MS_REMOUNT | MS_BIND, NULL);
	no_change("/m/f/a");
	if (umount("/m/f/a") || umount("/m/f") || umount("/m/e/a") || umount("/m/e")) FAIL("umount: %s", strerror(errno));
}

/* the disk as the directory an agent session may write to */
static void by_session(void)
{
	struct asess_attr a = { .size = sizeof a, .uid = 1000, .gid = 1000 };
	struct statvfs v;
	int st = -1;
	mkdir("/tmp", 01777); mkdir("/proc", 0755); mkdir("/dev", 0755);
	a.root = (uintptr_t)"/";
	a.rw_dir = (uintptr_t)"/m/a";
	long s = syscall(ASESS_SYSCALL, ASESS_CREATE, -1, &a, sizeof a);
	if (s < 0) { FAIL("session: %s", strerror(errno)); return; }
	fflush(stdout);
	long p = syscall(ASESS_SYSCALL, ASESS_SPAWN, (int)s, NULL, 0);
	if (!p) {
		if (statvfs("/m/a", &v)) _exit(3);
		_exit(!(v.f_flag & ST_RDONLY) ? 4 : mkdir("/m/a/new", 0755) == 0 ? 5 : 0);
	}
	if (p < 0) FAIL("session: spawn: %s", strerror(errno));
	else if (waitpid((pid_t)p, &st, 0) != p || st)
		FAIL("session: status %#x (4: it does not say that it is read-only, 5: written)", st);
	close((int)s);
}

/* every way to a writable mount of dev, each followed by every change */
static void bad_disk(const char *dev)
{
	way = "mount rw";
	if (mnt_or(dev, "/m/a", 0, NULL)) return;   /* refused altogether: nothing to write through */
	no_change("/m/a");
	way = "remount rw of a rw mount";
	long r = mount(NULL, "/m/a", NULL, MS_REMOUNT, NULL);
	said("remount,rw", r);
	if (!r) FAIL("remount,rw is answered with 0");
	no_change("/m/a");
	if (umount("/m/a")) FAIL("umount: %s", strerror(errno));

	way = "mount ro, remount rw";
	if (mnt_or(dev, "/m/a", MS_RDONLY, NULL)) return;
	no_change("/m/a");
	r = mount(NULL, "/m/a", NULL, MS_REMOUNT, NULL);
	if (!r) FAIL("remount,rw is answered with 0");
	no_change("/m/a");
	way = "second mount rw";
	if (!mnt_or(dev, "/m/b", 0, NULL)) { no_change("/m/b"); mount(NULL, "/m/b", NULL, MS_REMOUNT, NULL); no_change("/m/b"); umount("/m/b"); }
	way = "bind";
	mkdir("/m/c", 0755);
	if (mount("/m/a", "/m/c", NULL, MS_BIND, NULL)) FAIL("bind: %s", strerror(errno));
	stays_ro("/m/c");
	way = "rbind of what is around it";
	by_rbind();
	way = "session";
	by_session();
	way = "bind, remount,bind,rw";
	said("remount,bind,rw", mount(NULL, "/m/c", NULL, MS_REMOUNT | MS_BIND, NULL));
	no_change("/m/c");
	way = "bind, remount,rw";
	r = mount(NULL, "/m/c", NULL, MS_REMOUNT, NULL);
	if (!r) FAIL("remount,rw is answered with 0");
	no_change("/m/c");
	way = "bind of a directory";
	mkdir("/m/d", 0755);
	if (!mount("/m/a/dir", "/m/d", NULL, MS_BIND, NULL)) {
		mount(NULL, "/m/d", NULL, MS_REMOUNT | MS_BIND, NULL);
		refused("create", open("/m/d/new", O_CREAT | O_WRONLY, 0644), EROFS);
		umount("/m/d");
	}
	way = "mount_setattr";
	said("mount_setattr -ro", setattr_rw(AT_FDCWD, "/m/c"));
	no_change("/m/c");
	setattr_rw(AT_FDCWD, "/m/a");
	no_change("/m/a");
	umount("/m/c");
	way = "fspick";
	by_fspick("/m/a");
	way = "open_tree clone";
	int t = (int)syscall(SYS_open_tree, AT_FDCWD, "/m/a", TREE_CLONE);
	if (t >= 0) {
		setattr_rw(t, "");
		if (syscall(SYS_move_mount, t, "", AT_FDCWD, "/m/c", F_EMPTY_PATH) == 0) { no_change("/m/c"); umount("/m/c"); }
		close(t);
	} else said("open_tree", t);
	way = "new mount namespace";
	fflush(stdout);
	pid_t p = fork();
	if (!p) {
		fails = tries = 0;
		if (unshare(CLONE_NEWNS)) FAIL("unshare: %s", strerror(errno));
		mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
		no_change("/m/a");
		if (!mount(NULL, "/m/a", NULL, MS_REMOUNT, NULL)) FAIL("remount,rw is answered with 0");
		setattr_rw(AT_FDCWD, "/m/a");
		mount(NULL, "/m/a", NULL, MS_REMOUNT | MS_BIND, NULL);
		no_change("/m/a");
		if (!mnt_or(dev, "/m/b", 0, NULL)) no_change("/m/b");
		fflush(stdout);
		_exit(fails > 100 ? 100 : fails);
	}
	int st = 0;
	waitpid(p, &st, 0);
	fails += WIFEXITED(st) ? WEXITSTATUS(st) : 1;
	way = "fsopen";
	by_fsopen(dev);
	way = "umount with a file open";
	int fd = open("/m/a/old", O_RDONLY);
	if (umount2("/m/a", MNT_DETACH)) FAIL("lazy umount: %s", strerror(errno));
	sync();
	if (!mount(dev, "/m/a", "ext4", 0, NULL)) { no_change("/m/a"); umount("/m/a"); }
	if (fd >= 0) close(fd);
	sync();
	way = "left mounted at the power off";
	char left[64];
	snprintf(left, sizeof left, "/left/%s", disk);
	if (!mnt_or(dev, left, 0, NULL)) no_change(left);
}

static int put(const char *path, const char *s, int n)
{
	int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0644), r = fd < 0 ? -1 : 0;
	for (int i = 0; !r && i < n; i++) if (write(fd, s, strlen(s)) != (ssize_t)strlen(s)) r = -1;
	if (!r) r = fsync(fd);
	if (fd >= 0) close(fd);
	return r;
}

static void writable(const char *at)
{
	if (put(in(at, "written"), "written by the guard\n", 3000)) FAIL("no write: %s", strerror(errno));
	if (mkdir(in(at, "made"), 0755) && errno != EEXIST) FAIL("mkdir: %s", strerror(errno));
	if (put(in(at, "made/one"), "1\n", 1)) FAIL("no write in made: %s", strerror(errno));
}

static void half_log(const char *dev)
{
	way = "mount rw";
	if (mnt_or(dev, "/m/a", 0, NULL)) { FAIL("not mounted"); return; }
	writable("/m/a");
	if (umount("/m/a")) FAIL("umount: %s", strerror(errno));
}

static void ro_clean(const char *dev)
{
	way = "mount ro of a clean disk";
	if (mnt_or(dev, "/m/a", MS_RDONLY, NULL)) { FAIL("not mounted"); return; }
	no_change("/m/a");
	mkdir("/m/c", 0755);
	mount("/m/a", "/m/c", NULL, MS_BIND, NULL);   /* of a disk that may be written: only asked to be ro */
	no_change("/m/c");
	umount("/m/c");
	sync();
	if (umount("/m/a")) FAIL("umount: %s", strerror(errno));
	if (!mnt_or(dev, "/left/ROCLEAN", MS_RDONLY, NULL)) no_change("/left/ROCLEAN");
	sleep(6);   /* a round of the flusher */
}

static void ro_then_rw(const char *dev)
{
	way = "mount ro, remount rw of a clean disk";
	if (mnt_or(dev, "/m/a", MS_RDONLY, NULL)) { FAIL("not mounted"); return; }
	no_change("/m/a");
	if (mount(NULL, "/m/a", NULL, MS_REMOUNT, NULL)) FAIL("remount,rw: %s", strerror(errno));
	writable("/m/a");
	if (umount("/m/a")) FAIL("umount: %s", strerror(errno));
}

/* What e2fsck leaves in the superblock of a root mounted read-only that it found in
 * order: clean, no error noted, its checksum right. */
static int mark_checked(const char *dev)
{
	uint8_t sb[1024];
	uint32_t c = ~0u;
	int fd = open(dev, O_RDWR), r = -1;
	if (fd < 0) return -1;
	if (pread(fd, sb, sizeof sb, 1024) == sizeof sb) {
		sb[0x3A] = (uint8_t)((sb[0x3A] | 1) & ~2);
		for (int i = 0; i < 1020; i++) {
			c ^= sb[i];
			for (int k = 0; k < 8; k++) c = c >> 1 ^ (c & 1 ? 0x82F63B78u : 0);
		}
		memcpy(sb + 1020, &c, 4);
		if (pwrite(fd, sb, sizeof sb, 1024) == sizeof sb) r = fsync(fd);
	}
	close(fd);
	return r;
}

/* a boot's order: root read-only, e2fsck, remount for writing */
static void checked(const char *dev)
{
	way = "mount ro, checked, remount rw";
	if (mnt_or(dev, "/m/a", MS_RDONLY, NULL)) { FAIL("not mounted"); return; }
	if (mark_checked(dev)) FAIL("the superblock: %s", strerror(errno));
	if (mount(NULL, "/m/a", NULL, MS_REMOUNT, NULL)) FAIL("remount,rw: %s", strerror(errno));
	writable("/m/a");
	if (umount("/m/a")) FAIL("umount: %s", strerror(errno));
}

static void orphan(const char *dev)
{
	struct stat st;
	way = "a file with a name on the orphan list";
	if (mnt_or(dev, "/m/a", 0, NULL)) { FAIL("not mounted"); return; }
	if (stat("/m/a/old", &st)) FAIL("/old: %s", strerror(errno));
	else {
		printf("GUARD SAID %s: /old links %lu size %ld\n", disk, (unsigned long)st.st_nlink, (long)st.st_size);
		if (st.st_nlink != 1 || st.st_size == 0) FAIL("/old has %lu links and %ld bytes", (unsigned long)st.st_nlink, (long)st.st_size);
	}
	if (umount("/m/a")) FAIL("umount: %s", strerror(errno));
}

static void noload(const char *dev)
{
	way = "mount ro,noload";
	if (mnt_or(dev, "/m/a", MS_RDONLY, "noload")) return;
	if (umount("/m/a")) FAIL("umount: %s", strerror(errno));
}

/* writes until the power goes */
static void power_cut(const char *dev)
{
	char n[64];
	way = "power cut after ro, remount rw";
	if (mnt_or(dev, "/m/a", MS_RDONLY, NULL)) { FAIL("not mounted"); return; }
	if (mount(NULL, "/m/a", NULL, MS_REMOUNT, NULL)) FAIL("remount,rw: %s", strerror(errno));
	writable("/m/a");
	printf("GUARD CUT\n");
	fflush(stdout);
	for (int i = 0;; i++) {
		snprintf(n, sizeof n, "/m/a/made/f%d", i % 500);
		if (i % 3 == 2) unlink(n); else put(n, "again and again\n", 1 + i % 700);
	}
}

static void each(const char *prefix, void (*fn)(const char *))
{
	char ser[17], dev[64];
	for (char c = 'a'; c <= 'z'; c++) {
		snprintf(dev, sizeof dev, "/dev/vd%c", c);
		int fd = open(dev, O_RDONLY);
		if (fd < 0) continue;
		ssize_t n = pread(fd, ser, 16, 1024 + 0x78);
		close(fd);
		if (n != 16) continue;
		ser[16] = 0;
		if (strncmp(ser, prefix, strlen(prefix))) continue;
		disk = ser;
		tries = 0;
		mkdir(in("/left", ser), 0755);
		fn(dev);
		printf("GUARD DISK %s: %d changes tried\n", ser, tries);
		fflush(stdout);
	}
}

int main(void)
{
	mkdir("/proc", 0755); mkdir("/dev", 0755); mkdir("/sys", 0755); mkdir("/m", 0755); mkdir("/left", 0755);
	mount("proc", "/proc", "proc", 0, NULL);
	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	int fd = open("/dev/console", O_RDWR);
	if (fd >= 0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); }
	each("NOLOAD", noload);
	each("BAD", bad_disk);
	each("HALF", half_log);
	each("ROCLEAN", ro_clean);
	each("ROTHENRW", ro_then_rw);
	each("CHECKED", checked);
	each("ORPHAN", orphan);
	each("CUT", power_cut);
	printf("GUARD DONE %d failures\n", fails);
	fflush(stdout);
	sync();
	sleep(1);
	reboot(RB_POWER_OFF);
	for (;;) pause();
}
