/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A unix socket's pathname is its file, that file and no other, as on Linux.
 * Two sockets bound to the same path under different roots are both reached,
 * each by its own file. A socket whose file was unlinked does not answer for a
 * later socket's file, also when the filesystem gives that file the same inode
 * number (ext2 does: made here on a loop device; skipped without one). And the
 * end that accept() gives has its listener's name: both ends report it, and it
 * takes no other. Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/loop.h>
#include <sched.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } while (0)

static struct sockaddr_un name_of(const char *path)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
	return a;
}

/* a listening socket on path, bound by a child whose root is root (NULL: ours) */
static int listener(const char *root, const char *path)
{
	int s = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0), st = 0;
	pid_t p = fork();
	if (p == 0) {
		struct sockaddr_un a = name_of(path);
		/* an ordinary user has the right in a user namespace of its own */
		if (root && chroot(root) && (unshare(CLONE_NEWUSER) || chroot(root))) _exit(2);
		if (root && chdir("/")) _exit(3);
		_exit(bind(s, (struct sockaddr *)&a, sizeof a) || listen(s, 4));
	}
	waitpid(p, &st, 0);
	if (st) { FAIL("bind %s under %s: status %x", path, root ? root : "/", st); close(s); return -1; }
	return s;
}

/* connect() to path reaches want, and not other (-1: there is none) */
static void reaches(const char *path, int want, int other, const char *what)
{
	struct sockaddr_un a = name_of(path);
	int c = socket(AF_UNIX, SOCK_STREAM, 0);
	if (connect(c, (struct sockaddr *)&a, sizeof a)) FAIL("%s: connect: %s", what, strerror(errno));
	int o = accept(other, NULL, NULL);
	int w = accept(want, NULL, NULL);
	if (o >= 0) { FAIL("%s: another file's socket got the connection", what); close(o); }
	else if (w < 0) FAIL("%s: its socket did not get the connection", what);
	if (w >= 0) close(w);
	close(c);
}

static void other_root(void)
{
	char d[2][64], f[2][80];
	int s[2];
	for (int i = 0; i < 2; i++) {
		snprintf(d[i], sizeof d[i], "/tmp/unixname.%d.%d", (int)getpid(), i);
		snprintf(f[i], sizeof f[i], "%s/s", d[i]);
		if (mkdir(d[i], 0755)) FAIL("mkdir: %s", strerror(errno));
	}
	for (int i = 0; i < 2; i++) s[i] = listener(d[i], "/s");
	if (s[0] >= 0 && s[1] >= 0) {
		reaches(f[0], s[0], s[1], "the first root's /s");
		reaches(f[1], s[1], s[0], "the second root's /s");
	}
	for (int i = 0; i < 2; i++) {
		close(s[i]);
		unlink(f[i]);
		rmdir(d[i]);
	}
}

/* ── a filesystem that uses inode numbers again ──────────── */

#define BLK 1024
#define BLOCKS 256

static void w16(uint8_t *p, unsigned v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void w32(uint8_t *p, unsigned v) { w16(p, v & 0xffff); w16(p + 2, v >> 16); }

/* an empty ext2, 1 KiB blocks, one group, 16 inodes (6 free), root 01777 */
static void ext2_image(uint8_t *m)
{
	uint8_t *sb = m + BLK, *gd = m + 2 * BLK, *root = m + 5 * BLK + 128, *dir = m + 7 * BLK;
	memset(m, 0, BLK * BLOCKS);
	w32(sb, 16); w32(sb + 4, BLOCKS); w32(sb + 12, BLOCKS - 8); w32(sb + 16, 6);
	w32(sb + 20, 1); w32(sb + 32, 8192); w32(sb + 36, 8192); w32(sb + 40, 16);
	w16(sb + 54, 0xffff); w16(sb + 56, 0xef53); w16(sb + 58, 1); w16(sb + 60, 1);
	w32(sb + 76, 1); w32(sb + 84, 11); w16(sb + 88, 128); w32(sb + 96, 2);
	w32(gd, 3); w32(gd + 4, 4); w32(gd + 8, 5); w16(gd + 12, BLOCKS - 8); w16(gd + 14, 6); w16(gd + 16, 1);
	memset(m + 3 * BLK + 32, 0xff, BLK - 32); m[3 * BLK] = 0x7f; m[3 * BLK + 31] = 0x80;   /* blocks 1-7 */
	memset(m + 4 * BLK, 0xff, BLK); m[4 * BLK + 1] = 0x03;                                  /* inodes 1-10 */
	w16(root, 041777); w32(root + 4, BLK); w16(root + 26, 2); w32(root + 28, 2); w32(root + 40, 7);
	w32(dir, 2); w16(dir + 4, 12); dir[6] = 1; dir[7] = 2; dir[8] = '.';
	w32(dir + 12, 2); w16(dir + 16, BLK - 12); dir[18] = 2; dir[19] = 2; dir[20] = dir[21] = '.';
}

static void number_again(void)
{
	static uint8_t img[BLK * BLOCKS];
	char file[64], mnt[64], a[80], b[80], dev[32];
	snprintf(file, sizeof file, "/tmp/unixname.%d.img", (int)getpid());
	snprintf(mnt, sizeof mnt, "/tmp/unixname.%d.mnt", (int)getpid());
	snprintf(a, sizeof a, "%s/a", mnt);
	snprintf(b, sizeof b, "%s/b", mnt);
	ext2_image(img);
	int fd = open(file, O_RDWR | O_CREAT | O_EXCL, 0600), ctl = open("/dev/loop-control", O_RDWR), lo = -1, up = 0;
	int n = ctl < 0 ? -1 : ioctl(ctl, LOOP_CTL_GET_FREE);
	if (n >= 0) {
		snprintf(dev, sizeof dev, "/dev/loop%d", n);
		lo = open(dev, O_RDWR);
	}
	mkdir(mnt, 0755);
	if (write(fd, img, sizeof img) == (ssize_t)sizeof img && lo >= 0 && ioctl(lo, LOOP_SET_FD, fd) == 0)
		up = mount(dev, mnt, "ext2", 0, NULL) == 0;
	if (!up) printf("skip: no ext2 on a loop device here (%s)\n", strerror(errno));
	else {
		struct stat s1 = {0}, s2 = {0};
		int old = listener(NULL, a);
		stat(a, &s1);
		if (unlink(a)) FAIL("unlink: %s", strerror(errno));
		int new = listener(NULL, b);
		stat(b, &s2);
		printf("inode %lu, then %lu\n", (unsigned long)s1.st_ino, (unsigned long)s2.st_ino);
		if (old >= 0 && new >= 0) reaches(b, new, old, "a new file after an unlinked one");
		close(old);
		if (new >= 0) reaches(b, new, -1, "and once the old socket closed");
		close(new);
		unlink(b);
		if (umount(mnt)) FAIL("umount: %s", strerror(errno));
	}
	if (lo >= 0) ioctl(lo, LOOP_CLR_FD, 0);
	close(lo); close(ctl); close(fd);
	rmdir(mnt);
	unlink(file);
}

static void accepted_end(void)
{
	char path[64];
	snprintf(path, sizeof path, "/tmp/unixname.%d.l", (int)getpid());
	struct sockaddr_un want = name_of(path), got, own = { .sun_family = AF_UNIX };
	socklen_t full = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + strlen(path) + 1), l;
	int ls = listener(NULL, path), c = socket(AF_UNIX, SOCK_STREAM, 0);
	if (connect(c, (struct sockaddr *)&want, sizeof want)) FAIL("connect: %s", strerror(errno));
	int s = accept(ls, NULL, NULL);
	l = sizeof got;
	if (getsockname(s, (struct sockaddr *)&got, &l) || l != full || strcmp(got.sun_path, path)) FAIL("the accepted end's own name (length %d)", (int)l);
	l = sizeof got;
	if (getpeername(c, (struct sockaddr *)&got, &l) || l != full || strcmp(got.sun_path, path)) FAIL("the client's peer name (length %d)", (int)l);
	snprintf(own.sun_path + 1, sizeof own.sun_path - 1, "unixname.%d", (int)getpid());
	if (bind(s, (struct sockaddr *)&own, sizeof own) == 0 || errno != EINVAL) FAIL("a second name for the accepted end: %s", strerror(errno));
	if (bind(c, (struct sockaddr *)&own, sizeof own)) FAIL("a first name for the client: %s", strerror(errno));
	close(s);
	reaches(path, ls, c, "the listener once an accepted end closed");   /* it takes no name with it */
	close(c);
	close(ls);
	unlink(path);
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	other_root();
	number_again();
	accepted_end();
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
