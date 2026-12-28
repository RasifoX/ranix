/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A directory held open, or stood in, is that directory and not its name. Here
 * its name comes to lead to another one (something is mounted over it or over
 * its parent, it is renamed, its mount is moved, the root is replaced as
 * switch_root and pivot_root do), and that other one has files of the same
 * names. Every call that takes a path from the held directory must act in it,
 * and nothing may change in the other. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sched.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#ifndef SYS_open_tree
#define SYS_open_tree 428
#define SYS_move_mount 429
#endif

static int fails;
static char what[64];
#define T(c, ...) do { if (!(c)) { int e = errno; printf("FAIL %s: ", what); printf(__VA_ARGS__); printf(" (errno %d)\n", e); fails++; } } while (0)
#define MUST(c) do { if (!(c)) { printf("FAIL %s: preparing line %d errno %d\n", what, __LINE__, errno); fflush(stdout); _exit(1); } } while (0)

static void put(int dir, const char *name, const char *text)
{
	int fd = openat(dir, name, O_CREAT | O_TRUNC | O_WRONLY, 0644);
	MUST(fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text));
	close(fd);
}

static const char *get(int dir, const char *name)
{
	static char b[64];
	int fd = openat(dir, name, O_RDONLY);
	ssize_t n = fd >= 0 ? read(fd, b, sizeof b - 1) : -1;
	if (fd >= 0) close(fd);
	b[n > 0 ? n : 0] = 0;
	return b;
}

/* the same names in both, with who as their text; path is where it is now */
static void fill(const char *path, const char *who)
{
	int d = open(path, O_RDONLY | O_DIRECTORY);
	MUST(d >= 0);
	put(d, "file", who);
	put(d, "gone", who);
	put(d, "old", who);
	put(d, "acl", who);
	MUST(!symlinkat(who, d, "link") && !mkdirat(d, "edir", 0755) && !mkdirat(d, "sub", 0755) && !mkdirat(d, "at", 0755));
	put(d, "sub/in", who);
	MUST(!symlinkat("sub/in", d, "in"));
	close(d);
}

/* what is in the directory fd, read off the descriptor: every name once, sorted */
static int by_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
static void names(int fd, char *out, size_t cap)
{
	char *v[64];
	int n = 0;
	DIR *d = fdopendir(dup(fd));
	MUST(d);
	rewinddir(d);
	for (struct dirent *e; (e = readdir(d)) && n < 64; )
		if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) v[n++] = strdup(e->d_name);
	closedir(d);
	qsort(v, (size_t)n, sizeof *v, by_name);
	out[0] = 0;
	for (int i = 0; i < n; i++) { strncat(out, v[i], cap - strlen(out) - 2); strcat(out, " "); free(v[i]); }
}

static int has(int fd, const char *name)
{
	char all[2048], one[300];
	names(fd, all + 1, sizeof all - 1);
	all[0] = ' ';
	snprintf(one, sizeof one, " %s ", name);
	return strstr(all, one) != NULL;
}

/* the held one and the other, by descriptors of before */
typedef struct { int dir, file, gone, old, acl; } place_t;
static place_t look(const char *path)
{
	place_t p;
	p.dir = open(path, O_RDONLY | O_DIRECTORY);
	MUST(p.dir >= 0);
	p.file = openat(p.dir, "file", O_RDWR);
	p.gone = openat(p.dir, "gone", O_RDONLY);
	p.old = openat(p.dir, "old", O_RDONLY);
	p.acl = openat(p.dir, "acl", O_RDWR);
	MUST(p.file >= 0 && p.gone >= 0 && p.old >= 0 && p.acl >= 0);
	return p;
}

static int is(const struct stat *s, int fd) { struct stat t; return !fstat(fd, &t) && s->st_ino == t.st_ino && s->st_dev == t.st_dev; }

/* the ways a name comes to lead elsewhere */
enum { OVER, OVER_PARENT, RENAMED, MOUNT_MOVED, DETACHED, SWITCH_ROOT, PIVOT_ROOT, WAYS };
static const char *const way[] = { "mounted over", "parent mounted over", "renamed", "its mount moved", "its mount detached",
                                   "switch_root", "pivot_root" };
/* ".." is a step like any other: it goes into what is mounted on the directory */
#define COVERED(k)  ((k) == OVER || (k) == SWITCH_ROOT)
/* Linux mounts nothing in a tree that is no longer mounted itself */
#define DETACHED(k) ((k) == DETACHED || (k) == PIVOT_ROOT)

/* the calls that take a descriptor, from d: the held directory's, or AT_FDCWD */
static void at_calls(int k, int d, const place_t *h, const place_t *u)
{
	const char *up = COVERED(k) ? "other" : "held";
	struct stat s;
	char b[64] = "";
	int fd;
	T(!fstatat(d, "file", &s, 0) && is(&s, h->file), "fstatat is of another file");
	T(!strcmp(get(d, "file"), "held"), "openat reads \"%s\"", get(d, "file"));
	T(!strcmp(get(d, "in"), "held"), "a link in it leads to \"%s\"", get(d, "in"));
	T(readlinkat(d, "link", b, sizeof b - 1) == 4 && !strcmp(b, "held"), "readlinkat says \"%s\"", b);
	struct statx sx = { 0 };
	T(!syscall(SYS_statx, d, "file", 0, STATX_BASIC_STATS, &sx) && !fstat(h->file, &s) && sx.stx_ino == s.st_ino, "statx is of another file");
	T(!faccessat(d, "sub/in", R_OK, 0), "faccessat");

	fd = openat(d, "made", O_CREAT | O_EXCL | O_WRONLY, 0644);
	T(fd >= 0 && has(h->dir, "made"), "openat O_CREAT made it elsewhere");
	close(fd);
	T(!mkdirat(d, "mdir", 0755) && has(h->dir, "mdir"), "mkdirat made it elsewhere");
	T(!mknodat(d, "fifo", S_IFIFO | 0644, 0) && has(h->dir, "fifo"), "mknodat made it elsewhere");
	T(!symlinkat("x", d, "mlink") && has(h->dir, "mlink"), "symlinkat made it elsewhere");
	T(!linkat(d, "file", d, "hard", 0) && has(h->dir, "hard") && !fstat(h->file, &s) && s.st_nlink == 2, "linkat");
	T(!renameat(d, "old", d, "new") && has(h->dir, "new") && !has(h->dir, "old"), "renameat");
	T(!renameat(d, "new", d, "sub/new") && !has(h->dir, "new") && !strcmp(get(d, "sub/new"), "held"), "renameat into a directory of it");
	T(!unlinkat(d, "gone", 0) && !has(h->dir, "gone") && !fstat(h->gone, &s) && !s.st_nlink, "unlinkat");
	T(!unlinkat(d, "edir", AT_REMOVEDIR) && !has(h->dir, "edir"), "unlinkat of a directory");
	T(!fchmodat(d, "file", 0600, 0) && !fstat(h->file, &s) && (s.st_mode & 07777) == 0600, "fchmodat");
	T(!fchownat(d, "file", 5, 6, 0) && !fstat(h->file, &s) && s.st_uid == 5 && s.st_gid == 6, "fchownat");
	struct timespec t[2] = { { 100, 0 }, { 200, 0 } };
	T(!utimensat(d, "file", t, 0) && !fstat(h->file, &s) && s.st_mtime == 200, "utimensat");
	fd = openat(d, "acl", O_WRONLY | O_TRUNC);
	T(fd >= 0 && !fstat(h->acl, &s) && s.st_size == 0, "openat O_TRUNC");
	close(fd);

	/* a directory opened from it, and what is in that */
	fd = openat(d, "sub", O_RDONLY | O_DIRECTORY);
	T(fd >= 0 && !strcmp(get(fd, "in"), "held"), "from a directory opened in it: \"%s\"", get(fd, "in"));
	T(fd >= 0 && !strcmp(get(fd, "../file"), up), "by .. of a directory opened in it: \"%s\"", get(fd, "../file"));
	close(fd);
	if (DETACHED(k)) return;

	/* mounts: a copy of sub, put on the directory at */
	fd = (int)syscall(SYS_open_tree, d, "sub", 1 /* CLONE */ | O_CLOEXEC);
	T(fd >= 0 && !strcmp(get(fd, "in"), "held"), "open_tree: \"%s\"", fd >= 0 ? get(fd, "in") : "");
	T(fd >= 0 && !syscall(SYS_move_mount, fd, "", d, "at", 4 /* F_EMPTY_PATH */), "move_mount");
	T(!strcmp(get(d, "at/in"), "held"), "a mount put in it: \"%s\"", get(d, "at/in"));
	close(fd);
	T(!umount2(d == AT_FDCWD ? "at" : "/nowhere", 0) || d != AT_FDCWD, "umount of it");
	(void)u;
}

/* the calls that have only the current directory */
static void cwd_calls(int k, const place_t *h, const place_t *u)
{
	struct stat s;
	struct statfs f;
	char b[4096] = "";
	int fd;
	T(!stat("file", &s) && is(&s, h->file), "stat is of another file");
	T(!stat(".", &s) && is(&s, h->dir), "stat of . is of another directory");
	fd = open(".", O_RDONLY | O_DIRECTORY);
	T(!fstat(fd, &s) && is(&s, h->dir), "open of . is another directory");
	close(fd);
	T(!access("sub/in", R_OK), "access");
	T(!statfs("sub", &f), "statfs");
	T(!truncate("file", 2) && !fstat(h->file, &s) && s.st_size == 2, "truncate");
	T(!setxattr("file", "trusted.k", "v", 1, 0) && fgetxattr(h->file, "trusted.k", b, 9) == 1, "setxattr");
	T(getxattr("file", "trusted.k", b, 9) == 1 && b[0] == 'v', "getxattr");
	T(listxattr("file", b, sizeof b) > 0, "listxattr");
	T(!removexattr("file", "trusted.k") && fgetxattr(h->file, "trusted.k", b, 9) < 0, "removexattr");
	T(!mkdir("cdir", 0755) && has(h->dir, "cdir") && !rmdir("cdir") && !has(h->dir, "cdir"), "mkdir and rmdir");
	T(!symlink("y", "clink") && has(h->dir, "clink"), "symlink");
	T(!rename("clink", "clink2") && has(h->dir, "clink2") && !unlink("clink2") && !has(h->dir, "clink2"), "rename and unlink");

	int so = socket(AF_UNIX, SOCK_STREAM, 0), cl = socket(AF_UNIX, SOCK_STREAM, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX, .sun_path = "sock" };
	T(!bind(so, (struct sockaddr *)&a, sizeof a) && has(h->dir, "sock"), "bind made its socket elsewhere");
	T(!listen(so, 1) && !connect(cl, (struct sockaddr *)&a, sizeof a), "connect");
	close(so);
	close(cl);

	fflush(stdout);
	pid_t p = fork();
	if (!p) _exit(!chroot("sub") && !strcmp(get(AT_FDCWD, "/in"), "held") ? 0 : 1);
	int st = 1;
	waitpid(p, &st, 0);
	T(!st, "chroot into a directory of it");
	if (!DETACHED(k)) {
		T(!mount("held", "at", "tmpfs", 0, NULL), "mount");
		T(!statfs("at", &f) && f.f_type == 0x01021994 && !stat("at", &s) && s.st_dev != 0, "what was mounted is not there");
		T(!umount2("at", 0), "umount");
	}
	T(!chdir("sub") && !strcmp(get(AT_FDCWD, "in"), "held"), "chdir into it: \"%s\"", get(AT_FDCWD, "in"));
	T(!chdir("..") && !stat(".", &s) && is(&s, COVERED(k) ? u->dir : h->dir), "chdir ..");
}

#define TOP "/tmp/held"

static void tmpfs(const char *path) { MUST(!mkdir(path, 0755) || errno == EEXIST); MUST(!mount("t", path, "tmpfs", 0, NULL)); }

/* The held directory, opened (h) and, with stand, stood in; then the change;
 * then the other one, which has its name, in u. */
static void prepare(int k, int stand, place_t *h, place_t *u)
{
	MUST(!unshare(CLONE_NEWNS) && !mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL));
	tmpfs(TOP);
	if (k == OVER || k == OVER_PARENT || k == RENAMED) {
		MUST(!mkdir(TOP "/p", 0755) && !mkdir(TOP "/p/a", 0755));
		fill(TOP "/p/a", "held");
		*h = look(TOP "/p/a");
		if (stand) MUST(!chdir(TOP "/p/a"));
		if (k == OVER) MUST(!mount("t", TOP "/p/a", "tmpfs", 0, NULL));
		else if (k == OVER_PARENT) MUST(!mount("t", TOP "/p", "tmpfs", 0, NULL) && !mkdir(TOP "/p/a", 0755));
		else MUST(!rename(TOP "/p/a", TOP "/p/b") && !mkdir(TOP "/p/a", 0755));
		fill(TOP "/p/a", "other");
		*u = look(TOP "/p/a");
		return;
	}
	if (k == MOUNT_MOVED || k == DETACHED) {
		tmpfs(TOP "/m");
		MUST(!mkdir(TOP "/m/a", 0755) && !mkdir(TOP "/n", 0755));
		fill(TOP "/m/a", "held");
		*h = look(TOP "/m/a");
		if (stand) MUST(!chdir(TOP "/m/a"));
		if (k == MOUNT_MOVED) MUST(!mount(TOP "/m", TOP "/n", NULL, MS_MOVE, NULL));
		else MUST(!umount2(TOP "/m", MNT_DETACH));
		MUST(!mkdir(TOP "/m/a", 0755));
		fill(TOP "/m/a", "other");
		*u = look(TOP "/m/a");
		return;
	}
	/* a root of its own first, as an initramfs has, then another in its place */
	tmpfs(TOP "/r1");
	MUST(!chdir(TOP "/r1") && !mount(".", "/", NULL, MS_MOVE, NULL) && !chroot(".") && !chdir("/"));
	fill("/", "held");
	tmpfs("/nr");
	fill("/nr", "other");
	*h = look("/");
	if (k == SWITCH_ROOT) {
		MUST(!chdir("/nr") && !mount(".", "/", NULL, MS_MOVE, NULL));
	} else {
		MUST(!chdir("/nr") && !syscall(SYS_pivot_root, ".", ".") && !umount2(".", MNT_DETACH));
	}
	if (k == SWITCH_ROOT) MUST(!chroot("."));
	MUST(!chdir("/"));
	*u = look("/");
	MUST(!mkdir("/tmp", 0755) || errno == EEXIST);
	if (stand) MUST(!fchdir(h->dir));
}

static void one(int k, int how)
{
	static const char *const by[] = { "descriptor", "current directory", "fchdir" };
	snprintf(what, sizeof what, "%s, by %s", way[k], by[how]);
	place_t h, u;
	char had[2048], now[2048];
	struct stat a[4], b[4];
	prepare(k, how == 1, &h, &u);
	names(u.dir, had, sizeof had);
	MUST(!fstat(u.file, &a[0]) && !fstat(u.gone, &a[1]) && !fstat(u.old, &a[2]) && !fstat(u.acl, &a[3]));
	if (how == 2) MUST(!fchdir(h.dir));
	at_calls(k, how ? AT_FDCWD : h.dir, &h, &u);
	if (how) cwd_calls(k, &h, &u);
	names(u.dir, now, sizeof now);
	T(!strcmp(had, now), "the other directory had %s and has %s", had, now);
	MUST(!fstat(u.file, &b[0]) && !fstat(u.gone, &b[1]) && !fstat(u.old, &b[2]) && !fstat(u.acl, &b[3]));
	for (int i = 0; i < 4; i++)
		T(a[i].st_mode == b[i].st_mode && a[i].st_uid == b[i].st_uid && a[i].st_nlink == b[i].st_nlink && a[i].st_size == b[i].st_size &&
		  a[i].st_mtime == b[i].st_mtime, "the other directory's file %d was changed", i);
	fflush(stdout);
}

int main(int argc, char **argv)
{
	int only = argc > 2 ? atoi(argv[2]) : -1, all = 0;
	setvbuf(stdout, NULL, _IOLBF, 0);
	for (int k = 0; k < WAYS; k++)
		for (int how = 0; how < 3; how++) {
			if (only >= 0 && only != k * 3 + how) continue;
			pid_t p = fork();
			if (!p) { one(k, how); _exit(fails ? 1 : 0); }
			int st = 1;
			waitpid(p, &st, 0);
			if (st) { all++; printf("FAIL %s, how %d: status %x\n", way[k], how, st); }
		}
	rmdir(TOP);
	printf(all ? "FAIL test_heldplace: %d of %d\n" : "OK test_heldplace\n", all, WAYS * 3);
	return all != 0;
}
