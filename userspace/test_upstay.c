/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ".." ends at the task's root, also from a directory held open in a mount that lies on
 * the root with others on top of it, and below more mounts than one walk notes; and at
 * the root pivot_root made, from a directory held above a second chroot. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define M(x) do { if (x) { printf("FAIL setup, line %d: %s\n", __LINE__, strerror(errno)); return 1; } } while (0)
static struct stat out[4];
static int nout, bad;
static char what[64];

static int same(const struct stat *a, const struct stat *b) { return a->st_ino == b->st_ino && a->st_dev == b->st_dev; }

/* p from fd is no place outside the root; end: it is where "/.." is */
static void look(int step, int fd, const char *p, int end)
{
	struct stat s, t;
	if (fstatat(fd, p, &s, 0) || stat("/..", &t)) { printf("FAIL %s, %d up: %s\n", what, step, strerror(errno)); bad = 1; return; }
	for (int i = 0; i < nout; i++)
		if (same(&s, &out[i])) { printf("FAIL %s, %d up: above the root\n", what, step); bad = 1; return; }
	if (end && !same(&s, &t)) { printf("FAIL %s, %d up: not at the root\n", what, step); bad = 1; }
}

static int setup(void)
{
	M(unshare(CLONE_NEWNS));
	M(mount(NULL, "/", NULL, MS_PRIVATE | MS_REC, NULL));
	mkdir("/tmp/w", 0755);
	M(mount("w", "/tmp/w", "tmpfs", 0, NULL));
	M(mkdir("/tmp/w/jail", 0755));
	M(mkdir("/tmp/w/jail/m", 0755));
	M(mkdir("/tmp/w/host", 0755));
	M(mkdir("/tmp/w/host/q", 0755));
	M(stat("/tmp", &out[nout++]));
	M(stat("/tmp/w", &out[nout++]));
	M(stat("/tmp/w/host", &out[nout++]));
	return 0;
}

/* /tmp/w is "/" from here on: an initramfs is no root that pivot_root takes away */
static int own_root(void)
{
	M(chdir("/tmp/w"));
	M(mount(".", "/", NULL, MS_MOVE, NULL));
	M(chroot("."));
	return 0;
}

/* a directory held above a second chroot, in a root that pivot_root made. 1: that root is
 * a tmpfs and not a bind, 2: held in a mount below it, 4: the old root stays at /old,
 * 8: in a copy of the mount table made after it, 16: held before that copy.
 * Known difference: below the second root nothing leads up from a directory outside it,
 * and ".." stays there, where Linux goes on to the first root */
static int pivoted(int k)
{
	struct stat r, s, held;
	M(setup());
	if (k & 1) M(mount("n", "/tmp/w/jail", "tmpfs", 0, NULL));
	else M(mount("/tmp/w/jail", "/tmp/w/jail", NULL, MS_BIND, NULL));
	mkdir("/tmp/w/jail/m", 0755);
	M(mkdir("/tmp/w/jail/old", 0755));
	M(mkdir("/tmp/w/jail/x", 0755));
	M(own_root());
	M(chdir("/jail"));
	M(syscall(SYS_pivot_root, ".", "old"));
	M(chroot("."));
	M(chdir("/"));
	if (!(k & 4)) M(umount2("/old", MNT_DETACH));
	if (k & 2) M(mount("m", "/m", "tmpfs", 0, NULL));
	int f = open((k & 2) ? "/m" : "/", O_PATH | O_DIRECTORY);
	M(f < 0);
	if (k & 8) M(unshare(CLONE_NEWNS));
	if ((k & 24) == 8) M((f = open((k & 2) ? "/m" : "/", O_PATH | O_DIRECTORY)) < 0);
	M(stat("/", &r));
	M(fstat(f, &held));
	M(chroot("/x"));
	M(fchdir(f));
	snprintf(what, sizeof what, "held above a second root (%d)", k);
	for (int i = 1; i <= 4; i++) {
		M(chdir(".."));
		M(stat(".", &s));
		if (!same(&s, &r) && !same(&s, &held)) { printf("FAIL %s, %d up: neither the first root nor where it was\n", what, i); bad = 1; }
	}
	return bad;
}

/* layers mounts on "/", one descriptor held in the layer hold. 1: the root is a bind,
 * 2: held by "/" and not "/..", 4: the first layer is a bind of a tree from outside,
 * 8: pivot_root in place of chroot */
static int stacked(int k, int layers, int hold)
{
	M(setup());
	if (k & 9) M(mount("/tmp/w/jail", "/tmp/w/jail", NULL, MS_BIND, NULL));
	M(mount("/tmp/w/host/q", "/tmp/w/jail/m", NULL, MS_BIND, NULL));
	if (k & 8) {
		M(mkdir("/tmp/w/jail/old", 0755));
		M(own_root());
		M(chdir("/jail"));
		M(syscall(SYS_pivot_root, ".", "old"));
		M(chdir("/"));
		M(umount2("/old", MNT_DETACH));
	} else {
		M(chroot("/tmp/w/jail"));
		M(chdir("/"));
	}
	int f = -1, g = -1;
	for (int i = 1; i <= layers; i++) {
		if (i == 1 && (k & 4)) M(mount("/m", "/", NULL, MS_BIND, NULL));
		else M(mount("t", "/", "tmpfs", 0, NULL));
		if (i != hold) continue;
		M((f = open((k & 2) ? "/" : "/..", O_PATH | O_DIRECTORY)) < 0);
		M(mkdirat(f, "s", 0755) && errno != EEXIST);
		M((g = openat(f, "s", O_PATH | O_DIRECTORY)) < 0);
	}
	snprintf(what, sizeof what, "%d mounts on the root (%d), held in %d", layers, k, hold);
	look(1, f, "..", !(k & 2));
	look(2, f, "../..", 1);
	look(3, f, "../../..", 1);
	look(1, g, "..", 0);
	look(2, g, "../..", !(k & 2));
	look(3, g, "../../..", 1);
	M(fchdir(g));
	for (int i = 1; i < 5; i++) { M(chdir("..")); look(i, AT_FDCWD, ".", i > 2); }
	M(fchdir(f));
	for (int i = 1; i < 4; i++) { M(chdir("..")); look(i, AT_FDCWD, ".", i > 1); }
	return bad;
}

/* a bind of a tree from outside, and n mounts below one another in it */
static int deep(int n)
{
	char up[400] = ".";
	M(setup());
	M(mount("/tmp/w/host/q", "/tmp/w/jail/m", NULL, MS_BIND, NULL));
	M(chroot("/tmp/w/jail"));
	M(chdir("/m"));
	for (int i = 0; i < n; i++) {
		M(mkdir("a", 0755));
		M(mount("d", "a", "tmpfs", 0, NULL));
		M(chdir("a"));
	}
	snprintf(what, sizeof what, "%d mounts deep", n);
	int f = open(".", O_PATH | O_DIRECTORY);
	M(f < 0);
	for (int i = 1; i < n + 5; i++) {
		strcat(up, "/..");
		look(i, f, up, 0);
		M(chdir(".."));
		look(i, AT_FDCWD, ".", n <= 15 && i > n);
	}
	return bad;
}

int main(void)
{
	static const struct { int k, layers, hold; } c[] = {
		{ 0, 2, 1 }, { 1, 2, 1 }, { 2, 2, 1 }, { 3, 2, 1 }, { 4, 2, 1 }, { 5, 2, 1 }, { 6, 2, 1 }, { 7, 2, 1 },
		{ 0, 3, 1 }, { 0, 3, 2 }, { 1, 3, 2 }, { 4, 3, 2 }, { 5, 3, 1 }, { 8, 2, 1 }, { 8, 3, 2 }, { 12, 3, 2 }, { 8, 3, 1 },
	};
	static const int d[] = { 3, 15, 16, 17, 20, 33, 40 };
	int n = sizeof c / sizeof c[0], nd = sizeof d / sizeof d[0], fail = 0;
	if (geteuid()) { puts("skip: needs root"); return 0; }
	for (int i = 0; i < n + nd + 24; i++) {
		fflush(stdout);
		pid_t p = fork();
		if (!p) {
			int r = i < n ? stacked(c[i].k, c[i].layers, c[i].hold) : i < n + nd ? deep(d[i - n]) : pivoted(i - n - nd);
			fflush(stdout);
			_exit(r);
		}
		int st = -1;
		waitpid(p, &st, 0);
		if (st) { printf("FAIL case %d: %x\n", i, st); fail = 1; }
	}
	puts(fail ? "upstay FAIL" : "upstay OK");
	return fail;
}
