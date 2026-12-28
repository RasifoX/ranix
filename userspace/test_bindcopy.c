/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A bind with MS_REC gives each mount below its source a record of its own in the
 * copy: what is seen where, the flags of each, propagation, umount and umount -l,
 * mountinfo's parents, pivot_root and a copied namespace, and the limit on records.
 * Root. FAIL lines, then OK or FAILED n. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS_open_tree
#define SYS_open_tree  428
#define SYS_move_mount 429
#endif
#ifndef SYS_mount_setattr
#define SYS_mount_setattr 442
#endif
#define T   "/tmp/bindcopy"
#define REC 0x8000        /* AT_RECURSIVE */
#define RO  1ull          /* MOUNT_ATTR_RDONLY */

static int fails;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL %s (errno %d)\n", what, errno); fails++; } } while (0)

static int there(const char *p) { struct stat st; return stat(p, &st) == 0; }
static int make(const char *p) { int fd = open(p, O_CREAT | O_WRONLY, 0644); if (fd < 0) return 0; close(fd); return 1; }
static int refused(const char *p) { int fd = open(p, O_CREAT | O_WRONLY, 0644); if (fd >= 0) { close(fd); return 0; } return errno == EROFS; }
static int tmpfs(const char *p) { mkdir(p, 0755); return mount("t", p, "tmpfs", 0, NULL) == 0; }
static int bind_to(const char *a, const char *b, unsigned long rec) { mkdir(b, 0755); return mount(a, b, NULL, MS_BIND | rec, NULL) == 0; }

static long setattr(const char *p, unsigned flags, uint64_t set, uint64_t clr)
{
	uint64_t a[4] = { set, clr, 0, 0 };
	return syscall(SYS_mount_setattr, AT_FDCWD, p, flags, a, sizeof a);
}

/* The last mount shown at p: its ID, its parent's in *up; 0: none. *n: how many there are. */
static int shown(const char *p, int *up, int *n)
{
	static char line[4096];
	FILE *f = fopen("/proc/self/mountinfo", "r");
	int id = 0;
	*n = 0;
	while (f && fgets(line, sizeof line, f)) {
		int i, u;
		char at[1024];
		if (sscanf(line, "%d %d %*s %*s %1023s", &i, &u, at) != 3 || strcmp(at, p)) continue;
		id = i;
		*up = u;
		++*n;
	}
	if (f) fclose(f);
	return id;
}

/* T/s: a tmpfs with one on a and one on a/b (in a's) */
static void source(void)
{
	CHECK(tmpfs(T "/s") && tmpfs(T "/s/a") && tmpfs(T "/s/a/b"), "source: three mounts");
	CHECK(make(T "/s/top") && make(T "/s/a/mid") && make(T "/s/a/b/low"), "source: files");
}

static void clear(void)
{
	while (umount2(T "/s", MNT_DETACH) == 0) ;
	while (umount2(T "/c", MNT_DETACH) == 0) ;
	while (umount2(T "/d", MNT_DETACH) == 0) ;
}

static void what_is_seen(void)
{
	source();
	CHECK(bind_to(T "/s", T "/c", MS_REC), "seen: rbind");
	CHECK(there(T "/c/top") && there(T "/c/a/mid") && there(T "/c/a/b/low"), "seen: all of it in the copy");
	CHECK(bind_to(T "/s", T "/d", 0), "seen: bind");
	CHECK(there(T "/d/top") && !there(T "/d/a/mid"), "seen: a plain bind shows none below");
	/* made later: on the source, on the copy */
	mkdir(T "/s/later", 0755);
	CHECK(tmpfs(T "/s/later") && make(T "/s/later/x"), "seen: a later mount");
	CHECK(!there(T "/c/later/x"), "seen: not in the copy");
	CHECK(tmpfs(T "/c/a/new") && make(T "/c/a/new/y"), "seen: a mount made in the copy");
	CHECK(!there(T "/s/a/new/y"), "seen: not in the source");
	/* a part of the tree: what lies below it only */
	clear();
	source();
	CHECK(tmpfs(T "/s/z"), "seen: a neighbour");
	CHECK(bind_to(T "/s/a", T "/c", MS_REC), "seen: rbind of a part");
	CHECK(there(T "/c/mid") && there(T "/c/b/low"), "seen: the part and what is on it");
	int up, n;
	shown(T "/c/z", &up, &n);
	CHECK(n == 0, "seen: no neighbour");
	clear();
}

static void flags_apart(void)
{
	source();
	CHECK(bind_to(T "/s", T "/c", MS_REC), "flags: rbind");
	CHECK(mount(NULL, T "/c/a", NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL) == 0, "flags: remount the copy's");
	CHECK(refused(T "/c/a/w"), "flags: the copy refuses");
	CHECK(make(T "/s/a/w"), "flags: the source does not");
	CHECK(make(T "/c/w") && make(T "/c/a/b/w"), "flags: nor what is above and below it");
	CHECK(mount(NULL, T "/c", NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL) == 0, "flags: remount the top");
	CHECK(refused(T "/c/w2") && make(T "/c/a/b/w2"), "flags: the top alone");
	CHECK(setattr(T "/c", REC, RO, 0) == 0, "flags: all of the copy");
	CHECK(refused(T "/c/a/b/w3") && refused(T "/c/a/w3") && refused(T "/c/w3"), "flags: every one refuses");
	CHECK(make(T "/s/w3") && make(T "/s/a/w3") && make(T "/s/a/b/w3"), "flags: no source does");
	CHECK(setattr(T "/c/a", 0, 0, RO) == 0 && make(T "/c/a/w4") && refused(T "/c/a/b/w4"), "flags: one of them back");
	/* a copy takes the flags its source has at that moment */
	CHECK(setattr(T "/s/a", 0, RO, 0) == 0, "flags: source read-only");
	CHECK(bind_to(T "/s", T "/d", MS_REC) && refused(T "/d/a/w5") && make(T "/d/a/b/w5"), "flags: as the source's were");
	CHECK(setattr(T "/s/a", 0, 0, RO) == 0 && refused(T "/d/a/w6"), "flags: and then its own");
	struct statvfs v;
	CHECK(statvfs(T "/d/a", &v) == 0 && (v.f_flag & ST_RDONLY), "flags: statvfs of the copy");
	clear();
}

static void propagates(void)
{
	CHECK(tmpfs(T "/s") && mount(NULL, T "/s", NULL, MS_SHARED, NULL) == 0 && tmpfs(T "/s/a"), "prop: a shared source");
	CHECK(bind_to(T "/s", T "/c", MS_REC), "prop: rbind");
	CHECK(tmpfs(T "/s/a/late") && make(T "/s/a/late/x"), "prop: a later mount below");
	CHECK(there(T "/c/a/late/x"), "prop: reaches the copy");
	CHECK(tmpfs(T "/c/back") && make(T "/c/back/y") && there(T "/s/back/y"), "prop: and back");
	/* a tree mounted on a shared mount arrives whole */
	CHECK(tmpfs(T "/d") && tmpfs(T "/d/k") && make(T "/d/k/deep"), "prop: a tree");
	CHECK(bind_to(T "/d", T "/s/tree", MS_REC), "prop: rbind of it onto the source");
	CHECK(there(T "/s/tree/k/deep") && there(T "/c/tree/k/deep"), "prop: whole at both");
	CHECK(setattr(T "/c/tree", REC, RO, 0) == 0 && refused(T "/c/tree/k/w") && make(T "/s/tree/k/w"), "prop: with flags of their own");
	CHECK(umount2(T "/s/tree", MNT_DETACH) == 0, "prop: umount -l of the tree");
	CHECK(!there(T "/c/tree/k"), "prop: goes from both");
	/* a slave hears, and says nothing */
	CHECK(mount(NULL, T "/c", NULL, MS_SLAVE | MS_REC, NULL) == 0, "prop: slave");
	CHECK(tmpfs(T "/s/a/two") && make(T "/s/a/two/x") && there(T "/c/a/two/x"), "prop: the slave hears");
	CHECK(tmpfs(T "/c/a/own") && make(T "/c/a/own/x") && !there(T "/s/a/own/x"), "prop: says nothing");
	/* an unbindable one stays out, with what is on it */
	clear();
	source();
	CHECK(mount(NULL, T "/s/a", NULL, MS_UNBINDABLE, NULL) == 0, "prop: unbindable");
	CHECK(bind_to(T "/s", T "/c", MS_REC) && there(T "/c/top") && !there(T "/c/a/mid"), "prop: left out");
	int up, n;
	shown(T "/c/a/b", &up, &n);
	CHECK(n == 0, "prop: and what is on it");
	clear();
}

static void unmounting(void)
{
	source();
	CHECK(bind_to(T "/s", T "/c", MS_REC), "umount: rbind");
	CHECK(umount2(T "/c", 0) == -1 && errno == EBUSY, "umount: EBUSY with mounts on it");
	CHECK(umount2(T "/c/a", 0) == -1 && errno == EBUSY, "umount: and in the middle");
	CHECK(umount2(T "/c/a/b", 0) == 0, "umount: the lowest");
	CHECK(there(T "/s/a/b/low"), "umount: the source keeps its own");
	CHECK(umount2(T "/s", MNT_DETACH) == 0, "umount: -l of the source");
	CHECK(!there(T "/s/top") && !there(T "/s/a"), "umount: it is gone");
	CHECK(there(T "/c/top") && there(T "/c/a/mid"), "umount: the copy keeps the file systems");
	int fd = open(T "/c/a/mid", O_RDWR), dir = open(T "/c/a", O_RDONLY | O_DIRECTORY);
	CHECK(umount2(T "/c/a", 0) == -1 && errno == EBUSY, "umount: EBUSY with a file open");
	CHECK(umount2(T "/c", MNT_DETACH) == 0, "umount: -l takes the tree");
	int up, n;
	shown(T "/c", &up, &n);
	CHECK(n == 0, "umount: not listed");
	shown(T "/c/a", &up, &n);
	CHECK(n == 0, "umount: nor what was on it");
	CHECK(write(fd, "x", 1) == 1 && faccessat(dir, "mid", F_OK, 0) == 0, "umount: open files go on");
	CHECK(faccessat(dir, "../top", F_OK, 0) == -1, "umount: no way up from one");
	close(fd);
	close(dir);
	/* a bind of a directory keeps the file system, and a mount in it too */
	CHECK(tmpfs(T "/s") && mkdir(T "/s/in", 0755) == 0 && bind_to(T "/s/in", T "/c", 0) && tmpfs(T "/c/m"), "umount: a mount in a bind");
	CHECK(umount2(T "/s", 0) == 0, "umount: the first record goes");
	CHECK(make(T "/c/m/x") && make(T "/c/y"), "umount: the rest stays");
	clear();
}

static void listed(void)
{
	int us, na, nb, nc, a, b, c, n;
	source();
	CHECK(bind_to(T "/s", T "/c", MS_REC), "list: rbind");
	c = shown(T "/c", &us, &nc);
	a = shown(T "/c/a", &na, &n);
	CHECK(c && a && n == 1 && na == c, "list: a's copy is on the bind");
	b = shown(T "/c/a/b", &nb, &n);
	CHECK(b && n == 1 && nb == a, "list: b's copy is on a's");
	CHECK(shown(T "/s/a", &na, &n) != a, "list: an ID of its own");
	CHECK(mount(T "/c", T "/d", NULL, MS_MOVE, NULL) == 0 || (mkdir(T "/d", 0755) == 0 && mount(T "/c", T "/d", NULL, MS_MOVE, NULL) == 0), "list: move");
	CHECK(shown(T "/d", &us, &n) == c && shown(T "/d/a", &na, &n) == a && na == c, "list: the tree goes along");
	CHECK(there(T "/d/a/b/low") && !there(T "/c/top"), "list: and is there");
	clear();
	/* open_tree: the same copy, by fd */
	source();
	int t = (int)syscall(SYS_open_tree, AT_FDCWD, T "/s", 1u /* CLONE */ | REC);
	CHECK(t >= 0, "tree: open_tree");
	CHECK(tmpfs(T "/s/later"), "tree: a later mount");
	mkdir(T "/c", 0755);
	CHECK(faccessat(t, "a/b/low", F_OK, 0) == 0, "tree: seen by the fd");
	uint64_t ro[4] = { RO, 0, 0, 0 };
	CHECK(syscall(SYS_mount_setattr, t, "", 0x1000 | REC, ro, sizeof ro) == 0, "tree: flags of all while detached");
	CHECK(syscall(SYS_move_mount, t, "", AT_FDCWD, T "/c", 4u) == 0, "tree: move_mount");
	CHECK(there(T "/c/a/b/low") && refused(T "/c/a/b/w") && make(T "/s/a/b/w"), "tree: a copy with flags of its own");
	b = shown(T "/c/a/b", &nb, &n);
	CHECK(b && nb == shown(T "/c/a", &na, &n), "tree: parents");
	close(t);
	clear();
}

/* a sandbox as systemd makes one: rbind, flags, pivot_root(".", "."), umount -l "." */
static void sandbox(void)
{
	source();
	mkdir(T "/s/proc", 0755);
	mkdir(T "/s/own", 0755);
	pid_t p = fork();
	if (!p) {
		int was = fails, up, n;
		CHECK(unshare(CLONE_NEWNS) == 0, "sandbox: unshare");
		/* an initramfs is no root to pivot from: stand in a copy of it moved onto "/" */
		CHECK(bind_to("/", T "/r", MS_REC) && chdir(T "/r") == 0 && mount(".", "/", NULL, MS_MOVE, NULL) == 0 &&
		      chroot(".") == 0 && chdir("/") == 0, "sandbox: a root of its own");
		CHECK(bind_to(T "/s", T "/c", MS_REC), "sandbox: rbind");
		CHECK(bind_to(T "/c/a", T "/c/own", MS_REC), "sandbox: a bind in the copy");
		CHECK(setattr(T "/c", REC, RO, 0) == 0, "sandbox: read-only");
		CHECK(setattr(T "/c/own", 0, 0, RO) == 0, "sandbox: but one");
		CHECK(mount("proc", T "/c/proc", "proc", 0, NULL) == 0, "sandbox: proc");
		CHECK(chdir(T "/c") == 0 && syscall(SYS_pivot_root, ".", ".") == 0, "sandbox: pivot_root");
		CHECK(umount2(".", MNT_DETACH) == 0 && chdir("/") == 0, "sandbox: the old root goes");
		CHECK(there("/top") && there("/a/b/low") && there("/own/b/low"), "sandbox: seen");
		CHECK(refused("/w") && refused("/a/w") && refused("/a/b/w") && refused("/own/b/w"), "sandbox: refused");
		CHECK(make("/own/w"), "sandbox: allowed");
		CHECK(shown("/a", &up, &n) && n == 1, "sandbox: listed");
		CHECK(unshare(CLONE_NEWNS) == 0 && refused("/a/b/w2") && make("/own/w2"), "sandbox: the same in a copied namespace");
		_exit(fails - was ? 1 : 0);
	}
	int st = -1;
	waitpid(p, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "sandbox: child");
	CHECK(make(T "/s/a/b/after"), "sandbox: outside nothing changed");
	clear();
}

/* A copy comes under what covers its place, and a tree may lie on a peer of its own */
static void covered_and_nested(void)
{
	int up, n;
	CHECK(tmpfs(T "/p") && mount(NULL, T "/p", NULL, MS_SHARED, NULL) == 0, "covered: shared");
	mkdir(T "/p/d", 0755);
	mkdir(T "/p/e", 0755);
	CHECK(bind_to(T "/p", T "/q", 0) && mount(NULL, T "/q", NULL, MS_SLAVE, NULL) == 0, "covered: slave");
	CHECK(tmpfs(T "/q/d") && make(T "/q/d/over") && !there(T "/p/d/over"), "covered: its own");
	CHECK(tmpfs(T "/p/d") && make(T "/p/d/under"), "covered: one comes");
	CHECK(there(T "/q/d/over") && shown(T "/q/d", &up, &n) && n == 2, "covered: under it");
	CHECK(umount2(T "/q/d", 0) == 0 && there(T "/q/d/under"), "covered: and then seen");
	CHECK(umount2(T "/p/d", 0) == 0 && !there(T "/q/d/under") && !shown(T "/q/d", &up, &n), "covered: both go");

	CHECK(mount(T "/p", T "/p/d", NULL, MS_BIND, NULL) == 0 && tmpfs(T "/p/d/e") && make(T "/p/e/in"), "nested: made");
	CHECK(there(T "/p/d/e/in") && there(T "/q/e/in"), "nested: at every peer");
	CHECK(umount2(T "/p/d", MNT_DETACH) == 0 && !there(T "/p/d/e") && !there(T "/p/e/in"), "nested: one goes, and what was on it");
	CHECK(tmpfs(T "/p/e") && make(T "/p/e/again") && there(T "/q/e/again"), "nested: the peers work on");
	CHECK(umount2(T "/p", MNT_DETACH) == 0 && umount2(T "/q", MNT_DETACH) == 0 && !shown(T "/q/e", &up, &n), "nested: gone");
}

/* Memory the kernel's own blocks take, in KB */
static long slab(void)
{
	char line[128];
	long kb = 0;
	FILE *f = fopen("/proc/meminfo", "r");
	while (f && fgets(line, sizeof line, f)) if (sscanf(line, "Slab: %ld", &kb) == 1) break;
	if (f) fclose(f);
	return kb;
}

/* A bind of "/" in the namespace the test was started in goes whole: no record stays */
static void root_bind_freed(void)
{
	int bad = 0;
	mkdir(T "/r", 0755);
	for (int i = 0; i < 200; i++) bad |= mount("/", T "/r", NULL, MS_BIND, NULL) || umount2(T "/r", 0);
	long was = slab();
	for (int i = 0; i < 20000; i++) bad |= mount("/", T "/r", NULL, MS_BIND, NULL) || umount2(T "/r", i & 1 ? MNT_DETACH : 0);
	long now = slab();
	CHECK(!bad, "bind of the root: made and taken");
	if (now - was > 6000) { printf("FAIL bind of the root: %ld KB stay after 20000\n", now - was); fails++; }
	rmdir(T "/r");
}

/* The exit status of a child that runs f in a namespace of its own; 0: well */
static int alone(int (*f)(void))
{
	int st = -1;
	fflush(stdout);
	pid_t p = fork();
	if (!p) _exit(unshare(CLONE_NEWNS) ? 99 : f());
	waitpid(p, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : 100;
}

/* The caller's root and cwd are below a mount: unshare takes both over to the copy */
static int unshare_below(void)
{
	if (chroot(T "/s/a") || chdir("/b") || unshare(CLONE_NEWNS)) return 1;
	if (!there("low") || !there("/mid") || there("/top")) return 2;
	if (setattr(".", 0, RO, 0) || !refused("w") || !make("/w")) return 3;   /* mounts of the caller's own table */
	if (mount("t", "/b", "tmpfs", 0, NULL) || there("/b/low") || !there("low")) return 4;
	return chdir("..") || !there("mid") || chdir("..") || !there("mid") ? 5 : 0;
}

/* setns from below a mount: root and cwd are the joined table's */
static int join_from_below(void)
{
	int fd = open("/proc/self/ns/mnt", O_RDONLY);
	struct stat a, b;
	if (fd < 0 || stat("/", &a) || unshare(CLONE_NEWNS)) return 1;
	if (chroot(T "/s/a") || chdir("/b") || setns(fd, CLONE_NEWNS)) return 2;
	if (stat("/", &b) || a.st_dev != b.st_dev || a.st_ino != b.st_ino) return 3;
	if (stat(".", &b) || a.st_ino != b.st_ino || !there(T "/s/a/b/low")) return 4;
	return mount("t", T "/s/a/b", "tmpfs", 0, NULL) || there(T "/s/a/b/low") || umount2(T "/s/a/b", 0) ||
	       !there(T "/s/a/b/low") ? 5 : 0;
}

/* A task's root alone keeps a mount busy; -l takes it, and the task keeps what it has */
static int busy_by_root(void)
{
	int up[2], down[2];
	char c;
	if (pipe(up) || pipe(down)) return 1;
	pid_t p = fork();
	if (!p) {
		int bad = chroot(T "/s/a/b") || chdir("/") || write(up[1], "x", 1) != 1 || read(down[0], &c, 1) != 1;
		_exit(bad || !there("/low") || !make("/still"));
	}
	if (read(up[0], &c, 1) != 1) return 2;
	if (umount2(T "/s/a/b", 0) != -1 || errno != EBUSY) return 3;
	if (umount2(T "/s/a", 0) != -1 || errno != EBUSY) return 4;
	if (umount2(T "/s/a", MNT_DETACH) || there(T "/s/a/mid")) return 5;
	int st = -1;
	if (write(down[1], "x", 1) != 1 || waitpid(p, &st, 0) != p || st) return 6;
	return 0;
}

static void roots_and_tables(void)
{
	source();
	int r = alone(unshare_below);
	CHECK(r == 0, "unshare from below a mount");
	if (r) printf("  step %d\n", r);
	r = alone(join_from_below);
	CHECK(r == 0, "setns from below a mount");
	if (r) printf("  step %d\n", r);
	r = alone(busy_by_root);
	CHECK(r == 0, "umount under a task's root");
	if (r) printf("  step %d\n", r);
	clear();
}

/* A mount moves onto its own kind only, and only a mount moves */
static void moves_refused(void)
{
	CHECK(tmpfs(T "/m") && make(T "/file"), "move: made");
	mkdir(T "/dir", 0755);
	CHECK(mount(T "/m", T "/file", NULL, MS_MOVE, NULL) == -1 && errno == EINVAL, "move: a directory onto a file");
	CHECK(mount(T "/dir", T "/file", NULL, MS_MOVE, NULL) == -1 && errno == EINVAL, "move: no mount, onto a file");
	CHECK(mount(T "/dir", T "/none", NULL, MS_MOVE, NULL) == -1 && errno == ENOENT, "move: no mount, to nowhere");
	CHECK(mount(T "/m", T "/none", NULL, MS_MOVE, NULL) == -1 && errno == ENOENT, "move: to nowhere");
	CHECK(umount2(T "/m", 0) == 0, "move: it stayed");
}

/* Thousands of peers with a mount on each go in a moment: the time is not of each for each */
static void many_peers(void)
{
	enum { N = 6000 };
	char p[64];
	int bad = 0;
	struct timespec a, b;
	CHECK(tmpfs(T "/w") && tmpfs(T "/w/s"), "many peers: made");
	mkdir(T "/w/s/k", 0755);
	mount(NULL, T "/w/s", NULL, MS_SHARED, NULL);
	for (int i = 0; i < N; i++) {
		sprintf(p, T "/w/%d", i);
		mkdir(p, 0755);
		bad |= mount(T "/w/s", p, NULL, MS_BIND, NULL);
	}
	bad |= mount("k", T "/w/s/k", "tmpfs", 0, NULL);
	CHECK(!bad, "many peers: bound");
	CHECK(make(T "/w/5/k/x") && there(T "/w/s/k/x"), "many peers: one mount on all");
	clock_gettime(CLOCK_MONOTONIC, &a);
	bad = umount2(T "/w", MNT_DETACH);
	clock_gettime(CLOCK_MONOTONIC, &b);
	long ms = (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000;
	CHECK(!bad, "many peers: taken");
	if (ms > 1500) { printf("FAIL many peers: %ld ms to take them\n", ms); fails++; }
}

/* mountinfo is as long as the table */
static void all_listed(void)
{
	char at[64];
	int up, n, all = 1;
	CHECK(tmpfs(T "/s"), "all listed: a place");
	for (int i = 0; i < 300; i++) {
		snprintf(at, sizeof at, T "/s/%d", i);
		all &= tmpfs(at);
	}
	CHECK(all && bind_to(T "/s", T "/c", MS_REC), "all listed: made");
	CHECK(shown(T "/s/299", &up, &n) && n == 1 && shown(T "/c/299", &up, &n) && n == 1, "all listed: the last ones");
	CHECK(umount2(T "/c", MNT_DETACH) == 0 && umount2(T "/s", MNT_DETACH) == 0, "all listed: down");
}

/* Each bind of the tree into itself doubles its mounts: the number has an end,
 * and the call that would pass it leaves nothing behind. */
static void has_a_limit(void)
{
	char at[64];
	int i, r = 0, up, n;
	struct stat st;
	pid_t p = fork();
	if (!p) {
		if (unshare(CLONE_NEWNS) || !tmpfs(T "/s")) _exit(2);
		for (i = 0; i < 40; i++) {
			snprintf(at, sizeof at, T "/s/%d", i);
			if (mkdir(at, 0755)) _exit(3);
		}
		for (i = 0; i < 40 && !r; i++) {
			snprintf(at, sizeof at, T "/s/%d", i);
			r = mount(T "/s", at, NULL, MS_BIND | MS_REC, NULL) ? errno : 0;
		}
		if (r != ENOSPC && r != ENOMEM) { printf("limit: %d after %d\n", r, i); _exit(4); }
		if (stat(at, &st) || umount2(at, 0) != -1 || errno != EINVAL) _exit(5);   /* no part of it */
		_exit(umount2(T "/s", MNT_DETACH) ? 6 : 0);
	}
	int s = -1;
	waitpid(p, &s, 0);
	CHECK(WIFEXITED(s) && WEXITSTATUS(s) == 0, "limit: ENOSPC, and nothing half made");
	if (s) printf("limit: child status %x\n", s);
	shown(T "/s", &up, &n);
	CHECK(n == 0, "limit: clean after");
}

int main(void)
{
	mkdir("/tmp", 01777);
	mkdir(T, 0755);
	root_bind_freed();   /* before the unshare */
	if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL)) { perror("perror unshare"); return 1; }
	if (!tmpfs(T)) { perror("perror tmpfs"); return 1; }
	what_is_seen();
	flags_apart();
	propagates();
	unmounting();
	listed();
	sandbox();
	covered_and_nested();
	roots_and_tables();
	moves_refused();
	many_peers();
	all_listed();
	has_a_limit();
	umount2(T, MNT_DETACH);
	rmdir(T);
	if (fails) { printf("FAILED %d\n", fails); return 1; }
	printf("OK\n");
	return 0;
}
