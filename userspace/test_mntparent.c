/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A mounted filesystem's root leads out to the directory it was mounted in.
 * That directory may go while the mount lives on elsewhere, and everything that
 * then looks up from a mount below must not meet its freed memory:
 *  moved     a tmpfs with a mount inside is moved (MS_MOVE), its old
 *            mountpoint and the directory of it removed, their memory filled
 *            with other data; then the whole tree changes its propagation, as
 *            systemd does in each service's namespace, mountinfo still shows
 *            both mounts and ".." leads to the new place
 *  attached  the same with a mount that move_mount(2) attached, and moved after
 *  cwd       a task stands in a directory removed with the one above it: names
 *            cannot be made there, and ".." is asked without harm
 *  churn     many mounts moved and their old places removed, with propagation
 *            changes in between, in a namespace of its own and then in this one
 * The kernel panicked in the first (starting nginx on CachyOS). Root only, in
 * a mount namespace of its own. Prints OK. */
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
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#define TOP "/tmp/mntparent"
#define FILL_FILES 64
#define FILL_NAMES 8
#define FILL_SIZE  440      /* the allocation size of a directory entry in the kernel */

static int fails;
#define FAIL(...) do { printf("FAIL "); printf(__VA_ARGS__); putchar('\n'); fails++; } while (0)

static int touch(const char *p)
{
	int fd = open(p, O_CREAT | O_WRONLY, 0644);
	if (fd < 0) return -1;
	close(fd);
	return 0;
}

static int tmpfs(const char *p) { mkdir(p, 0755); return mount("t", p, "tmpfs", 0, NULL); }

/* Freed kernel memory of the size above is taken and filled with a pattern that
 * is no address: attributes on files of the arena */
static void fill(void)
{
	char v[FILL_SIZE], p[128], n[32];
	memset(v, 0xaa, sizeof v);
	mkdir(TOP "/fill", 0755);
	for (int i = 0; i < FILL_FILES; i++) {
		snprintf(p, sizeof p, TOP "/fill/f%d", i);
		if (touch(p)) continue;
		for (int k = 0; k < FILL_NAMES; k++) {
			snprintf(n, sizeof n, "trusted.fill%d", k);
			(void)setxattr(p, n, v, sizeof v, 0);
		}
	}
}

/* walks by path end the grace period removed names are kept for */
static void settle(void)
{
	struct stat st;
	for (int i = 0; i < 64; i++) (void)stat(TOP "/fill", &st);
}

static int in_mountinfo(const char *point)
{
	FILE *f = fopen("/proc/self/mountinfo", "r");
	char line[1024], at[512];
	int hit = 0;
	if (!f) return 0;
	while (fgets(line, sizeof line, f))
		if (sscanf(line, "%*s %*s %*s %*s %511s", at) == 1 && !strcmp(at, point)) hit = 1;
	fclose(f);
	return hit;
}

static void propagate(void)
{
	if (mount(NULL, "/", NULL, MS_REC | MS_SLAVE, NULL)) FAIL("rslave: %s", strerror(errno));
	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL)) FAIL("rprivate: %s", strerror(errno));
}

/* the mount at from goes to to; from and its directory from_dir are removed */
static int move_away(const char *from, const char *from_dir, const char *to)
{
	if (mount(from, to, NULL, MS_MOVE, NULL)) { FAIL("move %s: %s", from, strerror(errno)); return -1; }
	if (rmdir(from)) FAIL("rmdir %s: %s", from, strerror(errno));
	if (rmdir(from_dir)) FAIL("rmdir %s: %s", from_dir, strerror(errno));
	settle();
	fill();
	return 0;
}

static void look(const char *what, const char *at, const char *in, const char *dir)
{
	struct stat up, want;
	char path[256];
	propagate();
	if (!in_mountinfo(at) || !in_mountinfo(in)) FAIL("%s: a mount is missing from mountinfo", what);
	if (chdir(in)) { FAIL("%s: chdir: %s", what, strerror(errno)); return; }
	if (!getcwd(path, sizeof path) || strcmp(path, in)) FAIL("%s: getcwd says %s", what, path);
	if (stat("../..", &up) || stat(dir, &want)) FAIL("%s: stat: %s", what, strerror(errno));
	else if (up.st_ino != want.st_ino || up.st_dev != want.st_dev) FAIL("%s: ../.. is not %s", what, dir);
	if (chdir("/")) FAIL("%s: chdir /", what);
}

static void drop(const char *in, const char *at)
{
	if (umount(in)) FAIL("umount %s: %s", in, strerror(errno));
	if (umount(at)) FAIL("umount %s: %s", at, strerror(errno));
}

static void t_moved(void)
{
	mkdir(TOP "/a", 0755);
	mkdir(TOP "/b", 0755);
	mkdir(TOP "/b/m", 0755);
	if (tmpfs(TOP "/a/m") || tmpfs(TOP "/a/m/in")) { FAIL("moved: tmpfs: %s", strerror(errno)); return; }
	if (move_away(TOP "/a/m", TOP "/a", TOP "/b/m")) return;
	look("moved", TOP "/b/m", TOP "/b/m/in", TOP "/b");
	drop(TOP "/b/m/in", TOP "/b/m");
}

static void t_attached(void)
{
	int fs = (int)syscall(SYS_fsopen, "tmpfs", 0);
	if (fs < 0) { if (errno != ENOSYS) FAIL("fsopen: %s", strerror(errno)); return; }
	int m = syscall(SYS_fsconfig, fs, 6 /* CMD_CREATE */, NULL, NULL, 0) ? -1 : (int)syscall(SYS_fsmount, fs, 0, 0);
	mkdir(TOP "/c", 0755);
	mkdir(TOP "/c/m", 0755);
	mkdir(TOP "/d", 0755);
	mkdir(TOP "/d/m", 0755);
	if (m < 0 || syscall(SYS_move_mount, m, "", AT_FDCWD, TOP "/c/m", 4 /* F_EMPTY_PATH */))
		FAIL("attached: %s", strerror(errno));
	close(m);
	close(fs);
	if (tmpfs(TOP "/c/m/in")) { FAIL("attached: tmpfs: %s", strerror(errno)); return; }
	if (move_away(TOP "/c/m", TOP "/c", TOP "/d/m")) return;
	look("attached", TOP "/d/m", TOP "/d/m/in", TOP "/d");
	drop(TOP "/d/m/in", TOP "/d/m");
}

static void t_cwd(void)
{
	struct stat st;
	mkdir(TOP "/x", 0755);
	mkdir(TOP "/x/y", 0755);
	if (chdir(TOP "/x/y")) { FAIL("cwd: chdir: %s", strerror(errno)); return; }
	if (rmdir(TOP "/x/y") || rmdir(TOP "/x")) FAIL("cwd: rmdir: %s", strerror(errno));
	settle();
	fill();
	for (int i = 0; i < 8; i++) (void)stat("..", &st);
	(void)stat("../..", &st);
	if (touch("new") == 0 || errno != ENOENT) FAIL("cwd: a file was made in a removed directory");
	propagate();
	if (chdir("/")) FAIL("cwd: chdir /");
}

static void churn(int who, int rounds)
{
	char a[96], am[96], in[112], b[96];
	for (int i = 0; i < rounds; i++) {
		snprintf(a, sizeof a, TOP "/w%d_%d", who, i);
		snprintf(am, sizeof am, "%s/m", a);
		snprintf(in, sizeof in, "%s/in", am);
		snprintf(b, sizeof b, TOP "/t%d", who);
		mkdir(a, 0755);
		mkdir(b, 0755);
		if (tmpfs(am) || tmpfs(in)) { FAIL("churn: tmpfs: %s", strerror(errno)); return; }
		if (mount(am, b, NULL, MS_MOVE, NULL)) { FAIL("churn: move: %s", strerror(errno)); return; }
		if (rmdir(am) || rmdir(a)) FAIL("churn: rmdir: %s", strerror(errno));
		if (i % 4 == 0) fill();
		propagate();
		snprintf(in, sizeof in, "%s/in", b);
		drop(in, b);
	}
}

static void t_churn(void)
{
	pid_t p = fork();
	if (!p) {
		fails = 0;
		if (unshare(CLONE_NEWNS)) _exit(2);
		churn(1, 60);
		fflush(stdout);
		_exit(fails != 0);
	}
	int s = 0;
	if (waitpid(p, &s, 0) != p || s) FAIL("churn: the other namespace: status %x", s);
	churn(0, 60);
}

int main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL)) {
		printf("FAIL unshare: %s\n", strerror(errno));
		return 1;
	}
	mkdir(TOP, 0755);
	if (mount("arena", TOP, "tmpfs", 0, NULL)) {
		printf("FAIL arena: %s\n", strerror(errno));
		return 1;
	}
	t_moved();
	t_attached();
	t_cwd();
	t_churn();
	if (umount2(TOP, MNT_DETACH)) FAIL("umount arena: %s", strerror(errno));
	rmdir(TOP);
	puts(fails ? "FAILED" : "OK");
	return fails != 0;
}
