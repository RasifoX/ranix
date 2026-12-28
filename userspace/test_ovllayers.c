/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* An overlay of several lower directories. The topmost layer that has a name gives it;
 * a whiteout or an opaque directory in one layer hides what the layers below it have;
 * directories of one name are listed as one, every name once. What is changed goes to the
 * upper layer and the lower ones stay as they are; without an upper directory nothing can
 * be changed. lowerdir= takes up to 500 of them, the topmost first, with a '\' before a
 * ':' or ',' of a name, and none that is another layer or inside one.
 * test_ovllayers DIR: the layers in DIR, on a disk. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

static int fails;
static const char *what = "";
#define T(c, ...) do { if (!(c)) { int e_ = errno; printf("FAIL %s, line %d: ", what, __LINE__); printf(__VA_ARGS__); printf(" (errno %d)\n", e_); fails++; } } while (0)
#define MUST(c) do { if (!(c)) { printf("FAIL %s: preparing line %d errno %d\n", what, __LINE__, errno); fflush(stdout); _exit(1); } } while (0)
#define ENDS(call, want) do { errno = 0; long r_ = (long)(call); T(r_ < 0 && errno == (want), "%s: %ld, want errno %d", #call, r_, want); } while (0)
#define IS(path, text) T(!strcmp(get(path), text), "%s reads \"%s\", want \"%s\"", path, get(path), text)
#define LISTS(path, text) T(!strcmp(names(path), text), "%s has \"%s\", want \"%s\"", path, names(path), text)

#define TOP "/tmp/ovllayers"
#define OV TOP "/ov"
#define PLAIN ",redirect_dir=off,index=off,metacopy=off"   /* as Linux has it, whatever a distribution chose */
#define MOUNT(opts) mount("ov", OV, "overlay", 0, opts)

static void put(const char *path, const char *text)
{
	int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
	MUST(fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text));
	close(fd);
}

static const char *get(const char *path)
{
	static char b[64];
	int fd = open(path, O_RDONLY);
	ssize_t n = fd >= 0 ? read(fd, b, sizeof b - 1) : -1;
	if (fd >= 0) close(fd);
	b[n > 0 ? n : 0] = 0;
	return n < 0 ? "none" : b;
}

static int has(const char *path) { struct stat s; return !lstat(path, &s); }

/* the names in a directory, but . and .., in order */
static const char *names(const char *path)
{
	static char out[512];
	struct dirent **l;
	int n = scandir(path, &l, NULL, alphasort);
	out[0] = 0;
	for (int i = 0; i < n; i++) {
		if (strcmp(l[i]->d_name, ".") && strcmp(l[i]->d_name, "..")) snprintf(out + strlen(out), sizeof out - strlen(out), "%s ", l[i]->d_name);
		free(l[i]);
	}
	return n < 0 ? "none" : out;
}

static int gone(const char *p, const struct stat *s, int f, struct FTW *w) { (void)s; (void)f; (void)w; return remove(p); }
static int rm_r(const char *p) { return nftw(p, gone, 16, FTW_DEPTH | FTW_PHYS); }

static int white(const char *path) { return mknod(path, S_IFCHR, 0); }
static int opaque(const char *path) { return setxattr(path, "trusted.overlay.opaque", "y", 1, 0); }

static void umounted(void) { MUST(!umount(OV)); }

/* How the lower directories are named */
static void given(void)
{
	char o[4096], p[64];
	MUST(!mkdir(TOP "/a", 0755) && !mkdir(TOP "/b", 0755) && !mkdir(TOP "/b/in", 0755) && !mkdir(TOP "/c:d", 0755) && !mkdir(TOP "/e,f", 0755) && !mkdir(TOP "/g\\h", 0755));
	MUST(!mkdir(TOP "/u,p:r", 0755) && !mkdir(TOP "/w,k", 0755) && !mkdir(TOP "/w,k/in", 0755) && !mkdir(TOP "/link", 0755) && !mkdir(TOP "/n", 0755));
	put(TOP "/a/a", "a"), put(TOP "/a/who", "a");
	put(TOP "/b/b", "b"), put(TOP "/b/who", "b");
	put(TOP "/c:d/c", "c"), put(TOP "/c:d/who", "c");
	put(TOP "/e,f/e", "e"), put(TOP "/e,f/who", "e");
	put(TOP "/g\\h/g", "g"), put(TOP "/g\\h/who", "g");
	put(TOP "/file", "file");

	T(!MOUNT("lowerdir=" TOP "/a:" TOP "/b"), "two");
	LISTS(OV, "a b in who ");
	IS(OV "/who", "a");
	umounted();
	T(!MOUNT("lowerdir=" TOP "/b:" TOP "/a"), "two, the other way");
	IS(OV "/who", "b");
	umounted();
	T(!MOUNT("lowerdir=" TOP "/c\\:d:" TOP "/e\\,f:" TOP "/g\\\\h:" TOP "/a"), "names with ':', ',' and '\\'");
	LISTS(OV, "a c e g who ");
	IS(OV "/who", "c");
	umounted();
	T(!MOUNT("lowerdir=" TOP "/a:" TOP "/b,upperdir=" TOP "/u\\,p:r,workdir=" TOP "/w\\,k" PLAIN), "such names for the upper layer");
	put(OV "/new", "new");
	umounted();
	IS(TOP "/u,p:r/new", "new");

	/* relative, over symbolic links, as container programs give them */
	MUST(!symlink("../a", TOP "/link/A") && !symlink("../b", TOP "/link/B") && !chdir(TOP));
	T(!MOUNT("lowerdir=link/A:link/B"), "relative ones over links");
	LISTS(OV, "a b in who ");
	umounted();

	ENDS(MOUNT("lowerdir=" TOP "/a:" TOP "/none"), ENOENT);
	ENDS(MOUNT("lowerdir=" TOP "/a:" TOP "/file"), EINVAL);
	ENDS(MOUNT("lowerdir=" TOP "/a:" TOP "/b:" TOP "/a"), ELOOP);
	ENDS(MOUNT("lowerdir=" TOP "/b:" TOP "/b/in"), ELOOP);
	ENDS(MOUNT("lowerdir=" TOP "/b/in:" TOP "/b"), ELOOP);
	ENDS(MOUNT("lowerdir=" TOP "/a:" TOP "/b/in,upperdir=" TOP "/b,workdir=" TOP "/n" PLAIN), ELOOP);
	ENDS(MOUNT("lowerdir=" TOP "/a:" TOP "/b,upperdir=" TOP "/b,workdir=" TOP "/n" PLAIN), ELOOP);
	ENDS(MOUNT("lowerdir=" TOP "/a:" TOP "/w\\,k/in,upperdir=" TOP "/b,workdir=" TOP "/w\\,k" PLAIN), ELOOP);
	ENDS(MOUNT("lowerdir=:" TOP "/a:" TOP "/b"), EINVAL);

	/* 500 of them and not one more */
	MUST(!chdir(TOP "/n"));
	int at = snprintf(o, sizeof o, "lowerdir=");
	for (int i = 0; i < 501; i++) {
		snprintf(p, sizeof p, "%d", i);
		MUST(!mkdir(p, 0755));
		snprintf(p, sizeof p, "%d/%d", i, i);
		put(p, p);
		snprintf(p, sizeof p, "%d/who", i);
		put(p, p);
		at += snprintf(o + at, sizeof o - (size_t)at, "%d:", i);
	}
	o[at - 1] = 0;
	ENDS(MOUNT(o), EINVAL);
	*strrchr(o, ':') = 0;
	T(!MOUNT(o), "500 lower directories");
	struct dirent **l;
	int n = scandir(OV, &l, NULL, NULL);
	T(n == 503, "%d names, want 503", n);
	IS(OV "/who", "0/who");
	IS(OV "/499", "499/499");
	T(!has(OV "/500"), "500 is there");
	MUST(!chdir("/"));
	umounted();
}

/* The layers t, m and b, from the top. The upper one is TOP/rw/up. */
#define T_ TOP "/t"
#define M_ TOP "/m"
#define B_ TOP "/b"
#define LOWERS "lowerdir=" T_ ":" M_ ":" B_
#define UPPER ",upperdir=" TOP "/rw/up,workdir=" TOP "/rw/work" PLAIN
#define MANY 700

static int each_fs;   /* every layer a filesystem of its own */

static void in(const char *l, const char *path)
{
	char p[128];
	snprintf(p, sizeof p, TOP "/%s/%s", l, path);
	put(p, l);
}

static void layers(void)
{
	char p[128];
	static const char *const l[] = { "t", "m", "b" };
	for (int i = 0; i < 3; i++) {
		snprintf(p, sizeof p, TOP "/%s", l[i]);
		MUST(!mkdir(p, 0755) && (!each_fs || !mount(l[i], p, "tmpfs", 0, NULL)));
		static const char *const d[] = { "d", "d/e", "o", "p", "q", "many", "rm", "rm/in" };
		for (unsigned k = 0; k < sizeof d / sizeof *d; k++) {
			if (i == 1 && !strcmp(d[k], "d/e")) continue;
			snprintf(p, sizeof p, TOP "/%s/%s", l[i], d[k]);
			MUST(!mkdir(p, 0755));
			snprintf(p, sizeof p, "%s/%s", d[k], l[i]);
			in(l[i], p);
			snprintf(p, sizeof p, "%s/all", d[k]);
			in(l[i], p);
		}
		in(l[i], "all");
		if (i) in(l[i], "mb");
		in(l[i], l[i]);
		/* 0..299, 200..499, 400..699 */
		for (int k = 0; k < 300; k++) {
			snprintf(p, sizeof p, "many/%d", i * 200 + k);
			in(l[i], p);
		}
	}
	MUST(!opaque(M_ "/o") && !opaque(T_ "/p"));
	in("b", "hidden"), in("t", "shown"), in("b", "shown"), in("m", "away"), in("b", "away"), in("b", "q/hidden"), in("b", "q/b2");
	MUST(!white(M_ "/hidden") && !white(M_ "/shown") && !white(T_ "/away") && !white(M_ "/q/hidden") && !white(B_ "/lone"));
	/* a file over directories, a directory over a file over a directory, one over a whiteout */
	MUST(!mkdir(M_ "/fd", 0755) && !mkdir(B_ "/fd", 0755) && !mkdir(T_ "/df", 0755) && !mkdir(B_ "/df", 0755));
	MUST(!mkdir(T_ "/wd", 0755) && !mkdir(B_ "/wd", 0755) && !white(M_ "/wd"));
	in("t", "fd"), in("m", "fd/m"), in("b", "fd/b"), in("t", "df/t"), in("m", "df"), in("b", "df/b"), in("t", "wd/t"), in("b", "wd/b");
	MUST(!chmod(T_ "/d", 0750) && !chmod(M_ "/d", 0700) && !chmod(B_ "/d", 0711) && !chmod(B_ "/b", 04711));
	for (int i = 0; each_fs && i < 3; i++) {   /* a write to one is an error */
		snprintf(p, sizeof p, TOP "/%s", l[i]);
		MUST(!mount(NULL, p, NULL, MS_REMOUNT | MS_RDONLY, NULL));
	}
	MUST(!mkdir(TOP "/rw", 0755) && (!each_fs || !mount("rw", TOP "/rw", "tmpfs", 0, NULL)) && !mkdir(TOP "/rw/up", 0755) && !mkdir(TOP "/rw/work", 0755));
}

/* What the three show together, whatever is above them */
static void shows(void)
{
	struct stat s;
	LISTS(OV, "all b d df fd m many mb o p q rm shown t wd ");
	IS(OV "/all", "t"); IS(OV "/mb", "m"); IS(OV "/b", "b"); IS(OV "/shown", "t");
	T(!has(OV "/hidden") && !has(OV "/away") && !has(OV "/lone"), "a name with a whiteout over it is there");
	LISTS(OV "/d", "all b e m t ");
	LISTS(OV "/d/e", "all b t ");
	LISTS(OV "/o", "all m t ");
	LISTS(OV "/p", "all t ");
	LISTS(OV "/q", "all b b2 m t ");
	LISTS(OV "/df", "t ");
	LISTS(OV "/wd", "t ");
	IS(OV "/fd", "t"); IS(OV "/d/all", "t"); IS(OV "/d/m", "m"); IS(OV "/d/e/b", "b"); IS(OV "/q/b2", "b");
	T(!has(OV "/o/b") && !has(OV "/p/m") && !has(OV "/p/b") && !has(OV "/df/b") && !has(OV "/wd/b") && !has(OV "/q/hidden"), "a name below an opaque directory is there");
	T(!stat(OV "/d", &s) && (s.st_mode & 07777) == 0750, "d has mode %o, want the topmost's 750", s.st_mode & 07777);
	T(!stat(OV "/b", &s) && (s.st_mode & 07777) == 04711, "b has mode %o", s.st_mode & 07777);
}

static int ranix(void) { struct utsname u; return !uname(&u) && strstr(u.release, "ranix"); }

static struct { char path[96]; dev_t dev; ino_t ino; } seen[3000];
static int nseen;

/* Every name of the tree once, with a number no other file has */
static void walk(const char *dir)
{
	char p[96];
	struct dirent *e;
	struct stat s;
	DIR *d = opendir(dir);
	MUST(d);
	while ((e = readdir(d))) {
		if (!strcmp(e->d_name, "..")) continue;
		int self = !strcmp(e->d_name, ".");
		snprintf(p, sizeof p, self ? "%s" : "%s/%s", dir, e->d_name);
		if (lstat(p, &s)) { T(0, "%s is listed and not there", p); continue; }
		/* with a filesystem for each layer Linux lists a directory's number of the layer */
		if (!each_fs || ranix()) T(e->d_ino == s.st_ino, "%s is listed with number %llu, stat says %llu", p, (unsigned long long)e->d_ino, (unsigned long long)s.st_ino);
		if (self) continue;
		for (int i = 0; i < nseen; i++) {
			if (!strcmp(seen[i].path, p)) T(0, "%s is listed twice", p);
			else if (seen[i].dev == s.st_dev && seen[i].ino == s.st_ino) T(0, "%s and %s have one number", p, seen[i].path);
		}
		MUST(nseen < 3000);
		strcpy(seen[nseen].path, p);
		seen[nseen].dev = s.st_dev;
		seen[nseen++].ino = s.st_ino;
		if (S_ISDIR(s.st_mode)) walk(p);
	}
	closedir(d);
}

/* An overlay is a layer of another one, and that of no third */
static void nested(void)
{
	MUST(!mkdir(TOP "/1", 0755) && !mkdir(TOP "/2", 0755) && !mkdir(TOP "/3", 0755) && !mkdir(TOP "/4", 0755) && !mkdir(TOP "/ov2", 0755) && !mkdir(TOP "/ov3", 0755) && !mkdir(TOP "/n1", 0755) && !mkdir(TOP "/n2", 0755));
	MUST(!mount("2", TOP "/2", "tmpfs", 0, NULL));
	put(TOP "/1/f", "1"), put(TOP "/2/f", "2"), put(TOP "/2/g", "2"), put(TOP "/3/g", "3"), put(TOP "/3/h", "3");
	MUST(!MOUNT("lowerdir=" TOP "/1:" TOP "/2"));
	T(!mount("ov", TOP "/ov2", "overlay", 0, "lowerdir=" OV ":" TOP "/3"), "an overlay as a layer");
	LISTS(TOP "/ov2", "f g h ");
	IS(TOP "/ov2/f", "1");
	IS(TOP "/ov2/g", "2");
	IS(TOP "/ov2/h", "3");
	ENDS(mount("ov", TOP "/ov3", "overlay", 0, "lowerdir=" TOP "/ov2:" TOP "/4"), EINVAL);
	umount(TOP "/ov2");
	T(!mount("ov", TOP "/ov2", "overlay", 0, "lowerdir=" TOP "/3:" OV ",upperdir=" TOP "/n1,workdir=" TOP "/n2" PLAIN), "one below the topmost");
	put(TOP "/ov2/i", "i");
	LISTS(TOP "/ov2", "f g h i ");
	IS(TOP "/ov2/g", "3");
	IS(TOP "/ov2/f", "1");
	each_fs = 1;
	walk(TOP "/ov2");
	T(!unlink(TOP "/ov2/g") && !unlink(TOP "/ov2/f"), "unlink");
	LISTS(TOP "/ov2", "h i ");
	LISTS(OV, "f g ");
	umount(TOP "/ov2");
	umounted();
}

/* A place in the listing holds, whichever layer it is in */
static void places(void)
{
	static long at[MANY + 7];
	static char name[MANY + 7][16];
	DIR *d = opendir(OV "/many");
	struct dirent *e;
	int n = 0;
	MUST(d);
	for (long p = telldir(d); (e = readdir(d)) && n < MANY + 7; p = telldir(d), n++) {
		at[n] = p;
		snprintf(name[n], sizeof name[n], "%.15s", e->d_name);
	}
	T(n == MANY + 6, "%d names, want %d", n, MANY + 6);   /* t, m, b, all, . and .. */
	for (int i = 0; i < n; i += 37) {
		seekdir(d, at[i]);
		e = readdir(d);
		T(e && !strcmp(e->d_name, name[i]), "place %d has %s, had %s", i, e ? e->d_name : "nothing", name[i]);
	}
	closedir(d);
}

static void merged(void)
{
	layers();
	T(!MOUNT(LOWERS), "three lower directories");
	shows();
	walk(OV);
	T(nseen > MANY, "%d names in all", nseen);
	umounted();
}

/* Nothing to write to */
static void only_read(void)
{
	struct statvfs v;
	struct timespec t[2] = { { 5, 0 }, { 5, 0 } };
	layers();
	MUST(!MOUNT(LOWERS));
	ENDS(open(OV "/all", O_WRONLY), EROFS);
	ENDS(open(OV "/all", O_RDONLY | O_TRUNC), EROFS);
	ENDS(open(OV "/new", O_CREAT | O_WRONLY, 0644), EROFS);
	ENDS(mkdir(OV "/newd", 0755), EROFS);
	ENDS(mknod(OV "/pipe", S_IFIFO | 0644, 0), EROFS);
	ENDS(symlink("x", OV "/sym"), EROFS);
	ENDS(link(OV "/all", OV "/all2"), EROFS);
	ENDS(unlink(OV "/all"), EROFS);
	ENDS(rmdir(OV "/wd"), EROFS);
	ENDS(rename(OV "/all", OV "/all2"), EROFS);
	ENDS(chmod(OV "/all", 0600), EROFS);
	ENDS(chown(OV "/all", 1, 1), EROFS);
	ENDS(truncate(OV "/all", 0), EROFS);
	ENDS(utimensat(AT_FDCWD, OV "/all", t, 0), EROFS);
	ENDS(setxattr(OV "/all", "trusted.x", "y", 1, 0), EROFS);
	ENDS(access(OV "/all", W_OK), EROFS);
	T(!statvfs(OV, &v) && (v.f_flag & ST_RDONLY), "statvfs does not say read-only");
	ENDS(mount(NULL, OV, NULL, MS_REMOUNT, NULL), EROFS);
	T(!mount(NULL, OV, NULL, MS_REMOUNT | MS_RDONLY, NULL), "remount read-only");
	IS(OV "/all", "t");
	umounted();
}

static ino_t number(const char *p) { struct stat s; return lstat(p, &s) ? 0 : s.st_ino; }

/* An upper layer over the three */
static void changed(void)
{
	layers();
	MUST(!MOUNT(LOWERS UPPER));
	shows();
	places();
	static const char *const same[] = { OV "/all", OV "/mb", OV "/b", OV "/d", OV "/d/e", OV "/d/e/b", OV "/o", OV "/wd", OV "/df", OV "/d/m" };
	ino_t was[sizeof same / sizeof *same];
	for (unsigned i = 0; i < sizeof same / sizeof *same; i++) was[i] = number(same[i]);
	for (unsigned i = 0; i < sizeof same / sizeof *same; i++) {
		struct stat s;
		MUST(!lstat(same[i], &s));
		T(!chmod(same[i], s.st_mode & 07777), "chmod %s", same[i]);
		T(number(same[i]) == was[i], "%s has number %llu after the copy-up, had %llu", same[i], (unsigned long long)number(same[i]), (unsigned long long)was[i]);
	}
	shows();
	places();
	nseen = 0;
	walk(OV);

	/* a removed name is gone whichever layers have it, and can be made again */
	T(!unlink(OV "/all") && !has(OV "/all"), "unlink of a file of three layers");
	put(OV "/all", "new");
	IS(OV "/all", "new");
	T(!unlink(OV "/all") && !has(OV "/all"), "unlink of the new one");
	T(!unlink(OV "/b") && !has(OV "/b"), "unlink of a file of the lowest layer");
	put(OV "/hidden", "new");   /* under it is a whiteout of a lower layer */
	T(!unlink(OV "/hidden") && !has(OV "/hidden"), "unlink of a file over a lower whiteout");
	T(!mkdir(OV "/hidden", 0755), "a directory over a lower whiteout");
	LISTS(OV "/hidden", "");
	ENDS(rmdir(OV "/rm"), ENOTEMPTY);
	T(!rm_r(OV "/rm") && !has(OV "/rm"), "rm -r of a directory of three layers");
	T(!mkdir(OV "/rm", 0755), "mkdir in its place");
	LISTS(OV "/rm", "");
	T(!mkdir(OV "/rm/in", 0755), "mkdir in it");
	LISTS(OV "/rm/in", "");

	/* a file is written with what the lowest layer has */
	int fd = open(OV "/q/b2", O_WRONLY | O_APPEND);
	T(fd >= 0 && write(fd, "+", 1) == 1, "write");
	close(fd);
	IS(OV "/q/b2", "b+");
	IS(B_ "/q/b2", "b");

	ENDS(rename(OV "/d", OV "/d2"), EXDEV);
	T(!rename(OV "/mb", OV "/d/moved") && !has(OV "/mb"), "rename of a file");
	IS(OV "/d/moved", "m");
	T(!rename(OV "/hidden", OV "/mb"), "a directory comes to a name two layers have");
	LISTS(OV "/mb", "");

	/* the same when it is mounted anew */
	for (int i = 0; i < 2; i++) {
		LISTS(OV, "d df fd m many mb o p q rm shown t wd ");
		LISTS(OV "/d", "all b e m moved t ");
		LISTS(OV "/mb", "");
		LISTS(OV "/rm", "in ");
		LISTS(OV "/rm/in", "");
		LISTS(OV "/o", "all m t ");
		IS(OV "/q/b2", "b+");
		IS(OV "/d/moved", "m");
		umounted();
		if (!i) MUST(!MOUNT(LOWERS UPPER));
	}

	/* the upper layer becomes the topmost lower one of the next */
	MUST(!mkdir(TOP "/rw/up2", 0755));
	T(!MOUNT("lowerdir=" TOP "/rw/up:" T_ ":" M_ ":" B_ ",upperdir=" TOP "/rw/up2,workdir=" TOP "/rw/work" PLAIN), "a layer on top of the last");
	LISTS(OV, "d df fd m many mb o p q rm shown t wd ");
	LISTS(OV "/rm", "in ");
	LISTS(OV "/mb", "");
	T(!rm_r(OV "/many") && !has(OV "/many"), "rm -r of many names");
	umounted();
	IS(TOP "/t/all", "t"); IS(TOP "/b/rm/in/b", "b"); IS(TOP "/m/many/499", "m");
}

/* Tasks that change one merged directory at once, others that read it */
static void at_once(void)
{
	layers();
	MUST(!MOUNT(LOWERS UPPER));
	for (int k = 0; k < 6; k++) {
		if (fork()) continue;
		char p[64], q[64];
		for (int i = k; k < 4 && i < MANY; i += 4) {   /* a task has every fourth name for itself */
			snprintf(p, sizeof p, OV "/many/%d", i);
			snprintf(q, sizeof q, OV "/d/e/%d", i);
			const char *is = i < 300 ? "t" : i < 500 ? "m" : "b";
			IS(p, is);
			T(!chmod(p, 0600) && !rename(p, q) && !has(p), "%s", p);
			IS(q, is);
			T(!mkdir(p, 0755) && !rmdir(p) && !has(p), "mkdir %s", p);
			put(p, "again");
			IS(p, "again");
			T(!unlink(p) && !unlink(q) && !has(p) && !has(q), "unlink %s", p);
		}
		for (int i = 0; k >= 4 && i < 20; i++) {
			struct dirent **l;
			int n = scandir(k == 4 ? OV "/many" : OV "/d/e", &l, NULL, NULL);
			T(n >= 0, "scandir");
			for (int j = 0; j < n; j++) free(l[j]);
			free(l);
		}
		fflush(stdout);
		_exit(fails != 0);
	}
	for (int st; wait(&st) > 0; ) T(!st, "status %x", st);
	LISTS(OV "/many", "all b m t ");
	LISTS(OV "/d/e", "all b t ");
	T(!rm_r(OV "/many"), "rm -r");
	umounted();
}

static int run(const char *name, void (*f)(void), int fs, const char *disk)
{
	int st;
	what = name;
	each_fs = fs;
	fflush(stdout);
	if (!fork()) {
		char p[128];
		MUST(!unshare(CLONE_NEWNS) && !mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL));
		umask(022);
		mkdir(TOP, 0755);
		snprintf(p, sizeof p, "%s/ovllayers.%d", disk ? disk : "", (int)getpid());
		if (disk) MUST(!mkdir(p, 0755) && !mount(p, TOP, NULL, MS_BIND, NULL));
		else MUST(!mount("top", TOP, "tmpfs", 0, NULL));
		MUST(!mkdir(OV, 0755));
		f();
		if (disk) { umount2(TOP, MNT_DETACH); rm_r(p); }
		fflush(stdout);
		_exit(fails != 0);
	}
	wait(&st);
	if (st) printf("FAIL %s%s: status %x\n", name, fs ? ", a filesystem for each layer" : "", st);
	return st != 0;
}

int main(int argc, char **argv)
{
	const char *disk = argc > 1 ? argv[1] : NULL;
	int bad = run("given", given, 0, disk) + run("nested", nested, 0, disk);
	for (int fs = 0; fs < (disk ? 1 : 2); fs++)
		bad += run("merged", merged, fs, disk) + run("only read", only_read, fs, disk) + run("changed", changed, fs, disk) + run("at once", at_once, fs, disk);
	rmdir(TOP);
	printf(bad ? "FAIL: %d\n" : "OK\n", bad);
	return bad != 0;
}
