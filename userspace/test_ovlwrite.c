/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Every kind of write in an overlay over a read-only tree, in directories that only
 * the lower layer has, one inside the other: the directories above come up first, as
 * they were (owner, mode, times, attributes), the lower layer stays as it is, a name
 * that was removed can be made again, a file with two names is one file, a removed
 * directory is empty for who has it open, and tasks that do this at once get in nobody's
 * way. A walk of the tree (rm -r, find, tar, cp -a) meets the same files and directories
 * before and after they are copied up. test_ovlwrite lower|upper|both DIR: these layers in
 * DIR, on a disk. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

static int fails;
static const char *what = "";
#define T(c, ...) do { if (!(c)) { int e_ = errno; printf("FAIL %s, line %d: ", what, __LINE__); printf(__VA_ARGS__); printf(" (errno %d)\n", e_); fails++; } } while (0)
#define MUST(c) do { if (!(c)) { printf("FAIL %s: preparing line %d errno %d\n", what, __LINE__, errno); fflush(stdout); _exit(1); } } while (0)
#define ENDS(call, want) do { errno = 0; long r_ = (long)(call); T(r_ < 0 && errno == (want), "%s: %ld, want errno %d", #call, r_, want); } while (0)

#define TOP "/tmp/ovlwrite"
#define LO TOP "/lo"
#define UP TOP "/rw/up"
#define OV TOP "/ov"
#define BIG (300 * 1024)
#define MANY 1500
#define PLAIN ",redirect_dir=off,index=off,metacopy=off"   /* as Linux has it, whatever a distribution chose */
#define SWAP(a, b) syscall(SYS_renameat2, AT_FDCWD, a, AT_FDCWD, b, 2 /* RENAME_EXCHANGE */)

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

static void old(const char *path, int uid, int mode, long when, const char *mark)
{
	struct timespec t[2] = { { when, 7 }, { when, 7 } };
	if (mark) MUST(!lsetxattr(path, "trusted.mark", mark, strlen(mark), 0));
	MUST(!lchown(path, (uid_t)uid, (gid_t)uid + 1) && (mode < 0 || !chmod(path, (mode_t)mode)) && !utimensat(AT_FDCWD, path, t, AT_SYMLINK_NOFOLLOW));
}

static char pattern(int i) { return (char)('a' + i % 23); }

static const char *disk;
static int low_disk, up_disk;

/* An empty filesystem at dir, or an empty directory of the disk */
static int layer(const char *dir, const char *name, int on_disk)
{
	static int n;
	char p[128];
	if (!on_disk) return mount(name, dir, "tmpfs", 0, NULL);
	snprintf(p, sizeof p, "%s/ovlwrite.%s.%d.%d", disk, name, (int)getpid(), n++);
	return mkdir(p, 0755) || mount(p, dir, NULL, MS_BIND, NULL);
}

static void lower(void)
{
	MUST(!mkdir(LO, 0755) && !layer(LO, "lo", low_disk));
	MUST(!mkdir(LO "/a", 0755) && !mkdir(LO "/a/b", 0755) && !mkdir(LO "/a/b/c", 0755) && !mkdir(LO "/a/b/c/empty", 0755) && !mkdir(LO "/a/b/full", 0755));
	put(LO "/top", "low top");
	put(LO "/a/one", "low one");
	put(LO "/a/b/two", "low two");
	put(LO "/a/b/full/in", "low in");
	put(LO "/a/b/c/three", "low three");
	put(LO "/a/b/c/other", "low other");
	char *b = malloc(BIG);
	for (int i = 0; i < BIG; i++) b[i] = pattern(i);
	int fd = open(LO "/a/b/c/big", O_CREAT | O_WRONLY, 0644);
	MUST(fd >= 0 && write(fd, b, BIG) == BIG);
	close(fd);
	free(b);
	MUST(!symlink("a/b", LO "/way") && !symlink("one", LO "/a/link1") && !symlink("../a/b/two", LO "/a/link2") && !mkdir(LO "/many", 0755));
	for (int i = 0; i < MANY; i++) {
		char p[64];
		snprintf(p, sizeof p, LO "/many/%04d", i);
		put(p, "m");
	}
	MUST(!symlink("three", LO "/a/b/c/link") && !mkfifo(LO "/a/b/c/pipe", 0600));
	old(LO "/a/b/c/three", 31, 04750, 1003, "file");
	old(LO "/a/b/c/link", 32, -1, 1004, NULL);
	old(LO "/a/b/c/pipe", 33, 0640, 1005, NULL);
	old(LO "/a/b/c/big", 34, 0644, 1006, NULL);
	old(LO "/a/b/c", 13, 01770, 1013, "three");
	old(LO "/a/b", 12, 02711, 1012, "two");
	old(LO "/a", 11, 0751, 1011, "one");
	MUST(!mount(NULL, LO, NULL, MS_REMOUNT | MS_RDONLY | (low_disk ? MS_BIND : 0), NULL));
}

/* an overlay with an empty upper layer */
static void fresh(void)
{
	umount2(OV, MNT_DETACH);
	umount2(TOP "/rw", MNT_DETACH);
	MUST(!mkdir(TOP "/rw", 0755) || errno == EEXIST);
	MUST(!mkdir(OV, 0755) || errno == EEXIST);
	MUST(!layer(TOP "/rw", "rw", up_disk) && !mkdir(UP, 0755) && !mkdir(TOP "/rw/work", 0755));
	MUST(!mount("ov", OV, "overlay", 0, "lowerdir=" LO ",upperdir=" UP ",workdir=" TOP "/rw/work" PLAIN));
}

/* path in the upper layer is as it was below; by names too when nothing was made in it */
static void as_below(const char *rel, int times)
{
	char l[128], u[128], a[16] = "", b[16] = "";
	struct stat s, t;
	snprintf(l, sizeof l, "%s%s", LO, rel);
	snprintf(u, sizeof u, "%s%s", UP, rel);
	if (lstat(u, &t) || lstat(l, &s)) { T(0, "%s is not in the upper layer", rel); return; }
	T(s.st_mode == t.st_mode && s.st_uid == t.st_uid && s.st_gid == t.st_gid, "%s: mode %o owner %d:%d, below %o %d:%d", rel, t.st_mode, t.st_uid, t.st_gid,
	  s.st_mode, s.st_uid, s.st_gid);
	T(!times || (s.st_mtim.tv_sec == t.st_mtim.tv_sec && s.st_mtim.tv_nsec == t.st_mtim.tv_nsec), "%s: mtime %ld, below %ld", rel, (long)t.st_mtime, (long)s.st_mtime);
	ssize_t n = lgetxattr(l, "trusted.mark", a, sizeof a), m = lgetxattr(u, "trusted.mark", b, sizeof b);
	T(n == m && !strcmp(a, b), "%s: attribute \"%s\", below \"%s\"", rel, b, a);
	snprintf(l, sizeof l, "%s%s", OV, rel);
	T(!lstat(l, &s) && s.st_mode == t.st_mode && s.st_uid == t.st_uid && s.st_mtime == t.st_mtime, "%s: the overlay shows another", rel);
}

/* in /a/b/c, three levels down, or one or two: make in the directory at this depth */
static const char *const dir[] = { "", "/a", "/a/b", "/a/b/c" };

static void above(int depth) { for (int i = 1; i <= depth; i++) as_below(dir[i], i < depth); }

/* what an overlay shows before anything is written, and to those who held it before */
static void seen(void)
{
	fresh();
	T(!strcmp(names(OV), "a many top way "), "the root lists %s", names(OV));
	T(!strcmp(get(OV "/a/link1"), "low one") && !strcmp(get(OV "/a/link2"), "low two") && !strcmp(get(OV "/a/b/c/link"), "low three") &&
	  !strcmp(get(OV "/way/c/link"), "low three") && !strcmp(get(OV "/way/two"), "low two"), "links are not followed");
	/* every name once, though they go while the directory is read */
	DIR *d = opendir(OV "/many");
	int n = 0, bad = 0;
	for (struct dirent *e; (e = readdir(d)); ) {
		if (e->d_name[0] == '.') continue;
		n++;
		bad += unlinkat(dirfd(d), e->d_name, 0) != 0;
	}
	T(n == MANY && !bad && !strcmp(names(OV "/many"), ""), "%d names of %d, %d not removed, left: %s", n, MANY, bad, names(OV "/many"));
	rewinddir(d);
	for (int i = 0; i < 40; i++) {
		char p[64];
		snprintf(p, sizeof p, OV "/many/%04d", i);
		put(p, "again");
		if (i % 2) unlink(p);
	}
	n = 0;
	for (struct dirent *e; (e = readdir(d)); ) n += e->d_name[0] != '.';
	T(n == 20, "%d names, not 20", n);
	closedir(d);
	T(!rmdir(OV "/many") || errno == ENOTEMPTY, "rmdir");
	/* no two files with one number */
	struct stat s, t;
	fresh();
	for (int i = 0; i < 300; i++) {
		char p[64], q[64];
		snprintf(p, sizeof p, OV "/a/n%d", i);
		put(p, "n");
		MUST(!stat(p, &s));
		for (int j = 0; j < MANY; j += 1 + (i > 3) * 100) {
			snprintf(q, sizeof q, OV "/many/%04d", j);
			if (!stat(q, &t) && s.st_ino == t.st_ino && s.st_dev == t.st_dev) { T(0, "%s and %s are both number %ld", p, q, (long)s.st_ino); return; }
		}
	}
	/* opened before the copy-up: the file is the copy from then on */
	fresh();
	int fd = open(OV "/a/b/c/three", O_RDONLY), dfd = open(OV "/a/b/c", O_RDONLY | O_DIRECTORY), was = open(OV "/a/b/c/empty", O_RDONLY | O_DIRECTORY);
	char b[64] = "";
	int wfd = open(OV "/a/b/c/three", O_WRONLY | O_TRUNC);
	MUST(wfd >= 0 && write(wfd, "written", 7) == 7 && !close(wfd));
	T(read(fd, b, sizeof b - 1) > 0 && !strcmp(b, "written"), "an open file reads \"%s\"", b);
	T(!mkdirat(dfd, "held", 0700) && has(OV "/a/b/c/held") && has(UP "/a/b/c/held"), "mkdir in an open directory");
	close(fd);
	/* all who have a file open see it change */
	fd = open(OV "/a/one", O_RDWR);
	int fd2 = open(OV "/a/one", O_RDWR | O_APPEND);
	T(write(fd2, "+++", 3) == 3 && lseek(fd, 0, SEEK_END) == 10 && write(fd, "=", 1) == 1 && write(fd2, "+", 1) == 1 && lseek(fd, 0, SEEK_END) == 12 &&
	  !strcmp(get(OV "/a/one"), "low one+++=+"), "written by two: \"%s\"", get(OV "/a/one"));
	T(!rename(OV "/a/one", OV "/a/b/uno") && !ftruncate(fd, 3) && lseek(fd2, 0, SEEK_END) == 3 && !strcmp(get(OV "/a/b/uno"), "low"), "and after a rename: \"%s\"", get(OV "/a/b/uno"));
	close(fd);
	close(fd2);
	/* one file for all who open it: its locks, its mapped pages */
	fd = open(OV "/a/b/two", O_RDWR);
	fd2 = open(OV "/a/b/two", O_RDWR);
	T(!flock(fd, LOCK_EX), "flock");
	ENDS(flock(fd2, LOCK_EX | LOCK_NB), EWOULDBLOCK);
	char *m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	MUST(m != MAP_FAILED);
	memcpy(m, "MAP", 3);
	T(!strcmp(get(OV "/a/b/two"), "MAP two") && pwrite(fd2, "two", 3, 4) == 3 && pwrite(fd2, "w", 1, 0) == 1 && m[0] == 'w' && !strcmp(get(UP "/a/b/two"), "wAP two"),
	  "a shared mapping: \"%s\"", get(OV "/a/b/two"));
	munmap(m, 4096);
	close(fd);
	close(fd2);
	/* without a name: changed or not (Linux: EEXIST), it stays readable and the name stays away */
	fd = open(OV "/a/b/c/other", O_RDONLY);
	MUST(!unlink(OV "/a/b/c/other"));
	T((fchmod(fd, 0600) || (!fstat(fd, &s) && (s.st_mode & 07777) == 0600)) && !has(OV "/a/b/c/other"), "chmod of a removed file");
	T(read(fd, b, sizeof b - 1) == 9 && !memcmp(b, "low other", 9), "read of a removed file");
	close(fd);
	MUST(!rmdir(OV "/a/b/c/empty"));
	ENDS(mkdirat(was, "x", 0700), ENOENT);
	close(was);
	close(dfd);
}

static void made(void)
{
	for (int d = 1; d <= 3; d++)
		for (int k = 0; k < 6; k++) {
			static const char *const kind[] = { "mkdir", "create", "symlink", "mkfifo", "link", "socket" };
			char p[128], q[128], u[128];
			fresh();
			snprintf(p, sizeof p, OV "%s/new", dir[d]);
			snprintf(u, sizeof u, UP "%s/new", dir[d]);
			snprintf(q, sizeof q, OV "%s/%s", dir[d], d == 1 ? "one" : d == 2 ? "two" : "three");
			int r = -1, fd;
			errno = 0;
			if (k == 0) r = mkdir(p, 0750);
			else if (k == 1) { r = fd = open(p, O_CREAT | O_EXCL | O_WRONLY, 0640); if (fd >= 0) close(fd); }
			else if (k == 2) r = symlink("x", p);
			else if (k == 3) r = mkfifo(p, 0600);
			else if (k == 4) r = link(q, p);
			else {
				struct sockaddr_un a = { .sun_family = AF_UNIX };
				snprintf(a.sun_path, sizeof a.sun_path, "%.100s", p);
				fd = socket(AF_UNIX, SOCK_STREAM, 0);
				r = bind(fd, (struct sockaddr *)&a, sizeof a);
				close(fd);
			}
			T(r >= 0 && has(p) && has(u), "%s, %d down", kind[k], d);
			if (r >= 0) above(d);
			if (k == 4 && r >= 0) {
				struct stat a, b;
				T(!stat(p, &a) && !stat(q, &b) && a.st_ino == b.st_ino && a.st_nlink == 2 && b.st_nlink == 2, "link, %d down: not one file", d);
			}
			T(!has(LO "/a/new") && !has(LO "/a/b/new") && !has(LO "/a/b/c/new"), "%s: the lower layer was changed", kind[k]);
		}
}

static void changed(void)
{
	struct stat s;
	fresh();
	T(!chmod(OV "/a/b/c/three", 0600) && !stat(OV "/a/b/c/three", &s) && (s.st_mode & 07777) == 0600 && s.st_uid == 31, "chmod");
	T(!strcmp(get(OV "/a/b/c/three"), "low three") && s.st_mtime == 1003, "after chmod \"%s\"", get(OV "/a/b/c/three"));
	above(2);
	fresh();
	T(!chown(OV "/a/b/two", 77, 78) && !stat(OV "/a/b/two", &s) && s.st_uid == 77 && s.st_gid == 78, "chown");
	above(1);
	fresh();
	T(!setxattr(OV "/a/b/c/three", "trusted.new", "v", 1, 0) && getxattr(OV "/a/b/c/three", "trusted.new", NULL, 0) == 1, "setxattr");
	as_below("/a/b/c/three", 1);
	fresh();
	T(!truncate(OV "/a/b/c/big", 5) && !strcmp(get(OV "/a/b/c/big"), "abcde"), "truncate: \"%s\"", get(OV "/a/b/c/big"));
	fresh();
	int fd = open(OV "/a/b/c/three", O_WRONLY | O_APPEND);
	T(fd >= 0 && write(fd, "+", 1) == 1 && !strcmp(get(OV "/a/b/c/three"), "low three+"), "append: \"%s\"", get(OV "/a/b/c/three"));
	close(fd);
	above(2);
	fresh();
	fd = open(OV "/a/b/c/three", O_WRONLY | O_TRUNC);
	T(fd >= 0 && write(fd, "x", 1) == 1 && !strcmp(get(OV "/a/b/c/three"), "x"), "O_TRUNC: \"%s\"", get(OV "/a/b/c/three"));
	close(fd);
	fresh();
	T(!chmod(OV "/a/b/c", 0700) && !stat(OV "/a/b/c", &s) && (s.st_mode & 07777) == 0700, "chmod of a directory");
	above(2);
	fresh();
	T(!lchown(OV "/a/b/c/link", 55, 56) && !lstat(OV "/a/b/c/link", &s), "lchown of a link");
	T(s.st_uid == 55 && S_ISLNK(s.st_mode), "after lchown: %u %o", s.st_uid, s.st_mode);
	T(!strcmp(get(OV "/a/b/c/link"), "low three"), "the link leads to \"%s\"", get(OV "/a/b/c/link"));
	T(!chmod(OV "/a/b/c/pipe", 0666) && !lstat(OV "/a/b/c/pipe", &s) && s.st_mode == (S_IFIFO | 0666) && s.st_uid == 33, "chmod of a pipe");
	/* all of a big one comes up */
	fresh();
	T(!chmod(OV "/a/b/c/big", 0600), "chmod of a big file");
	fd = open(OV "/a/b/c/big", O_RDONLY);
	char *b = malloc(BIG);
	int bad = read(fd, b, BIG) != BIG;
	for (int i = 0; i < BIG && !bad; i++) bad = b[i] != pattern(i);
	T(!bad, "its data");
	free(b);
	close(fd);
	T(!strcmp(get(LO "/a/b/c/three"), "low three") && !lstat(LO "/a/b/c/big", &s) && s.st_size == BIG && (s.st_mode & 07777) == 0644, "the lower layer was changed");
}

static void removed(void)
{
	fresh();
	T(!unlink(OV "/a/b/c/three") && !has(OV "/a/b/c/three") && !strstr(names(OV "/a/b/c"), "three"), "unlink: %s", names(OV "/a/b/c"));
	above(3);
	ENDS(unlink(OV "/a/b/c/three"), ENOENT);
	int fd = open(OV "/a/b/c/three", O_CREAT | O_EXCL | O_RDWR, 0644);
	T(fd >= 0 && !strcmp(get(OV "/a/b/c/three"), "") && strstr(names(OV "/a/b/c"), "three"), "made again: \"%s\"", get(OV "/a/b/c/three"));
	close(fd);
	T(!unlink(OV "/a/b/c/three") && !has(OV "/a/b/c/three"), "removed again");
	T(!mkdir(OV "/a/b/c/three", 0755) && !strcmp(names(OV "/a/b/c/three"), ""), "a directory of that name");
	T(!rmdir(OV "/a/b/c/three") && !symlink("two", OV "/a/b/c/three") && !unlink(OV "/a/b/c/three") && !mkfifo(OV "/a/b/c/three", 0600), "a link, a pipe of that name");
	ENDS(rmdir(OV "/a/b/full"), ENOTEMPTY);
	ENDS(unlink(OV "/a/b/full"), EISDIR);
	ENDS(rmdir(OV "/a/b/two"), ENOTDIR);
	T(!rmdir(OV "/a/b/c/empty") && !has(OV "/a/b/c/empty"), "rmdir");
	T(!unlink(OV "/a/b/full/in") && !rmdir(OV "/a/b/full") && !has(OV "/a/b/full"), "rmdir once it is empty");
	T(!mkdir(OV "/a/b/full", 0755) && !strcmp(names(OV "/a/b/full"), "") && !has(OV "/a/b/full/in"), "made again it has %s", names(OV "/a/b/full"));
	put(OV "/a/b/full/in", "new");
	T(!strcmp(get(OV "/a/b/full/in"), "new"), "a file in it");
	T(has(LO "/a/b/full/in") && has(LO "/a/b/c/three") && has(LO "/a/b/c/empty"), "the lower layer was changed");
	/* all of it */
	fresh();
	T(!system("rm -r " OV "/a 2>&1") || access("/bin/rm", X_OK), "rm -r");
	if (!access("/bin/rm", X_OK)) T(!has(OV "/a") && !strcmp(names(OV), "many top way "), "after rm -r: %s", names(OV));
}

static void renamed(void)
{
	fresh();
	T(!rename(OV "/a/b/c/three", OV "/a/b/c/moved") && !has(OV "/a/b/c/three") && !strcmp(get(OV "/a/b/c/moved"), "low three"), "rename: \"%s\"", get(OV "/a/b/c/moved"));
	above(3);
	T(!strcmp(names(OV "/a/b/c"), "big empty link moved other pipe "), "after it: %s", names(OV "/a/b/c"));
	fresh();
	T(!rename(OV "/a/b/c/three", OV "/a/one") && !strcmp(get(OV "/a/one"), "low three") && !has(OV "/a/b/c/three"), "over a lower file: \"%s\"", get(OV "/a/one"));
	fresh();
	T(!rename(OV "/a/b/two", OV "/a/b/c/two") && !strcmp(get(OV "/a/b/c/two"), "low two") && !has(OV "/a/b/two"), "one down");
	T(!rename(OV "/a/b/c/two", OV "/a/b/two") && !strcmp(get(OV "/a/b/two"), "low two") && !has(OV "/a/b/c/two"), "and back over its own whiteout");
	put(OV "/a/b/c/tmp", "saved");
	T(!rename(OV "/a/b/c/tmp", OV "/a/b/c/three") && !strcmp(get(OV "/a/b/c/three"), "saved") && !has(OV "/a/b/c/tmp"), "a new file over a lower one");
	T(!unlink(OV "/a/b/c/three") && !has(OV "/a/b/c/three"), "unlink of that");
	T(!mkdir(OV "/a/b/c/dir", 0755) && !mkdir(OV "/a/b/c/dir/in", 0755) && !rename(OV "/a/b/c/dir", OV "/a/b/dir") && has(OV "/a/b/dir/in") && !has(OV "/a/b/c/dir"), "a new directory");
	ENDS(rename(OV "/a/b/dir", OV "/a/b/dir/in/dir"), EINVAL);
	T(!rename(OV "/a/b/dir", OV "/a/b/c/empty") && has(OV "/a/b/c/empty/in") && !has(OV "/a/b/dir"), "a new directory over an empty lower one");
	ENDS(rename(OV "/a/b/c/empty", OV "/a/b/full"), ENOTEMPTY);
	ENDS(rename(OV "/a/b/full", OV "/a/b/elsewhere"), EXDEV);
	T(has(OV "/a/b/full/in") && !has(OV "/a/b/elsewhere"), "after EXDEV");
	T(!rename(OV "/a/b/c/link", OV "/a/link") && !rename(OV "/a/b/c/pipe", OV "/a/pipe") && has(OV "/a/link") && has(OV "/a/pipe") && !has(OV "/a/b/c/link"), "a link, a pipe");
	ENDS(rename(OV "/a/b/two", OV "/a/b/full"), EISDIR);
	/* two names swapped: a lower file and a new one, two new directories, one of them with a file */
	fresh();
	put(OV "/a/new", "new");
	T(!SWAP(OV "/a/new", OV "/a/b/two") && !strcmp(get(OV "/a/new"), "low two") && !strcmp(get(OV "/a/b/two"), "new"), "a file swapped with a lower one");
	MUST(!mkdir(OV "/a/d1", 0755) && !mkdir(OV "/a/b/d2", 0755) && !mkdir(OV "/a/d1/in1", 0755));
	int fd = open(OV "/a/d1", O_RDONLY | O_DIRECTORY);
	T(!SWAP(OV "/a/d1", OV "/a/b/d2") && has(OV "/a/b/d2/in1") && !strcmp(names(OV "/a/d1"), ""), "two directories swapped");
	T(!mkdirat(fd, "in2", 0755) && has(OV "/a/b/d2/in2"), "mkdir in a swapped directory held open");
	T(!SWAP(OV "/a/new", OV "/a/b/d2") && has(OV "/a/new/in2") && !strcmp(get(OV "/a/b/d2"), "low two"), "a directory swapped with a file");
	ENDS(SWAP(OV "/a/new", OV "/a/new/in2"), EINVAL);
	ENDS(SWAP(OV "/a/new", OV "/a/b/full"), EXDEV);
	T(!mkdirat(fd, "in3", 0755) && has(OV "/a/new/in3"), "mkdir in it again");
	close(fd);
	T(!strcmp(get(LO "/a/one"), "low one") && has(LO "/a/b/c/three") && has(LO "/a/b/two"), "the lower layer was changed");
}

/* the errno of an open by somebody who owns nothing here, 0 if they may */
static int stranger(const char *path)
{
	fflush(stdout);
	pid_t p = fork();
	if (!p) _exit(setgroups(0, NULL) || setgid(4242) || setuid(4242) ? 99 : open(path, O_RDONLY) < 0 ? errno : 0);
	int st = 0;
	waitpid(p, &st, 0);
	return WEXITSTATUS(st);
}

/* On Linux a copy is listed with its own number, not the one stat gives, unless both
 * layers are on one filesystem. Here it is one number everywhere. */
static int ranix(void) { struct utsname u; return !uname(&u) && strstr(u.release, "ranix"); }

static int same(const struct stat *s, const struct stat *t) { return s->st_ino == t->st_ino && s->st_dev == t->st_dev; }

/* A walk as rm -r, find and tar make it: a directory that is opened is the one that was
 * looked at, and the way back up leads to where it was entered from. listing: what is
 * read has the numbers stat has. rm: all goes on the way. How many names there were. */
static int walk(int at, const char *name, int listing, int rm)
{
	struct stat s, t;
	int n = 0, fd = fstatat(at, name, &s, AT_SYMLINK_NOFOLLOW) ? -1 : openat(at, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
	if (fd < 0) { T(0, "opening %s", name); return 0; }
	DIR *d = fdopendir(fd);
	for (struct dirent *e; (e = readdir(d)); ) {
		if (fstatat(fd, e->d_name, &t, AT_SYMLINK_NOFOLLOW)) { T(0, "%s/%s", name, e->d_name); continue; }
		if (listing) T(e->d_ino == t.st_ino, "%s/%s is listed with %llx and has %llx", name, e->d_name, (unsigned long long)e->d_ino, (unsigned long long)t.st_ino);
		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
		n++;
		if (S_ISDIR(t.st_mode)) n += walk(fd, e->d_name, listing, rm);
		else if (rm) T(!unlinkat(fd, e->d_name, 0), "unlink %s/%s", name, e->d_name);
	}
	T(!fstat(fd, &t) && same(&s, &t), "%s became another directory", name);
	T(!fstatat(fd, "..", &s, 0) && !fstat(at, &t) && same(&s, &t), "the way back up from %s", name);
	closedir(d);
	if (rm) T(!unlinkat(at, name, AT_REMOVEDIR), "rmdir %s", name);
	return n;
}

/* A file or directory is known by its number: it is the same after the copy-up, and
 * after the cache has forgotten the name */
static void numbers(void)
{
	static const char *const at[] = { OV "/a", OV "/a/b", OV "/a/b/c", OV "/a/b/c/three", OV "/a/b/c/big", OV "/a/b/c/link", OV "/a/b/c/pipe" };
	enum { N = sizeof at / sizeof at[0] };
	struct stat was[N], s, t;
	fresh();
	int top = open(OV, O_RDONLY | O_DIRECTORY), c = open(OV "/a/b/c", O_RDONLY | O_DIRECTORY);
	for (int i = 0; i < N; i++) MUST(!lstat(at[i], &was[i]));
	T(walk(top, "a", 1, 0) == 14, "names in a");
	MUST(!chmod(at[3], 0600) && !truncate(at[4], 5) && !lchown(at[5], 5, 5) && !chmod(at[6], 0600) && !link(at[3], OV "/a/again"));
	for (int round = 0; round < 2; round++) {
		for (int i = 0; i < N; i++)
			T(!lstat(at[i], &s) && same(&s, &was[i]), "%s was %llx on %llx, copied up it is %llx on %llx", at[i], (unsigned long long)was[i].st_ino, (unsigned long long)was[i].st_dev,
			  (unsigned long long)s.st_ino, (unsigned long long)s.st_dev);
		T(!lstat(OV "/a/again", &s) && same(&s, &was[3]), "the second name of a copy");
		T(!fstat(c, &s) && same(&s, &was[2]) && !fstatat(c, "..", &s, 0) && same(&s, &was[1]) && !fstatat(c, "three", &s, 0) && same(&s, &was[3]), "from a directory that was open");
		T(walk(top, "a", ranix(), 0) == 15, "names in a, some copied up");
		int fd = ranix() ? open("/proc/sys/vm/drop_caches", O_WRONLY) : -1;
		if (fd >= 0) { MUST(write(fd, "2", 1) == 1); close(fd); }
	}
	T(walk(top, "a", ranix(), 1) == 15 && !has(OV "/a") && walk(top, "many", 1, 1) == MANY && !has(OV "/many"), "everything removed on a walk");
	close(c);
	close(top);
	/* both layers on one filesystem; two names below, of which one is changed: two files */
	MUST(!umount2(OV, MNT_DETACH) && !mkdir(TOP "/rw/low", 0755) && !mkdir(TOP "/rw/low/d", 0755) && !mkdir(TOP "/rw/low/d/e", 0755));
	put(TOP "/rw/low/d/e/f", "f");
	put(TOP "/rw/low/d/e/1", "both");
	MUST(!link(TOP "/rw/low/d/e/1", TOP "/rw/low/d/e/2") && !mount("ov", OV, "overlay", 0, "lowerdir=" TOP "/rw/low,upperdir=" UP ",workdir=" TOP "/rw/work" PLAIN));
	top = open(OV, O_RDONLY | O_DIRECTORY);
	T(walk(top, "d", 1, 0) == 4 && !stat(OV "/d/e/1", &s) && !stat(OV "/d/e/2", &t) && same(&s, &t), "two names of one file below");
	put(OV "/d/e/1", "one");
	MUST(!chmod(OV "/d/e/f", 0600));
	T(walk(top, "d", 1, 0) == 4 && !stat(OV "/d/e/1", &s) && !stat(OV "/d/e/2", &t) && !same(&s, &t) && !strcmp(get(OV "/d/e/2"), "both"), "one of them changed");
	MUST(!stat(OV "/d/e", &was[0]));
	T(walk(top, "d", 1, 1) == 4 && !mkdir(OV "/d", 0755) && !mkdir(OV "/d/e", 0755) && !stat(OV "/d/e", &s) && !same(&s, &was[0]) && walk(top, "d", 1, 0) == 1, "a new directory by an old name is another");
	close(top);
}

/* y is x once more: names, kinds, modes, owners, times and contents. The time of a symbolic
 * link is left out: busybox's cp does not keep it. */
static int alike(const char *x, const char *y)
{
	struct stat s, t;
	struct dirent **l, **m;
	char p[512], q[512];
	if (lstat(x, &s) || lstat(y, &t) || s.st_mode != t.st_mode || s.st_uid != t.st_uid || s.st_gid != t.st_gid || (!S_ISLNK(s.st_mode) && s.st_mtime != t.st_mtime) || (!S_ISDIR(s.st_mode) && s.st_size != t.st_size)) {
		T(0, "%s is not as %s", y, x);
		return 0;
	}
	if (S_ISREG(s.st_mode)) {
		char *a = malloc((size_t)s.st_size + 1), *b = malloc((size_t)s.st_size + 1);
		int f = open(x, O_RDONLY), g = open(y, O_RDONLY), is = read(f, a, (size_t)s.st_size + 1) == s.st_size && read(g, b, (size_t)s.st_size + 1) == s.st_size && !memcmp(a, b, (size_t)s.st_size);
		T(is, "the contents of %s", y);
		close(f); close(g); free(a); free(b);
		return is;
	}
	if (!S_ISDIR(s.st_mode)) return 1;
	int n = scandir(x, &l, NULL, alphasort), k = scandir(y, &m, NULL, alphasort), is = n == k && n > 0;
	T(is, "%d names in %s, %d in %s", k, y, n, x);
	for (int i = 0; is && i < n; i++) {
		if (!strcmp(l[i]->d_name, ".") || !strcmp(l[i]->d_name, "..")) continue;
		snprintf(p, sizeof p, "%s/%s", x, l[i]->d_name);
		snprintf(q, sizeof q, "%s/%s", y, m[i]->d_name);
		is = !strcmp(l[i]->d_name, m[i]->d_name) && alike(p, q);
	}
	return is;
}

/* The tools themselves over what only the lower layer has, those that are there */
static void tools(void)
{
	static const struct { const char *name, *run; int makes; } tool[] = {
		{ "cp", "cp -a a new", 1 },
		{ "tar", "mkdir x && tar cf - a | tar xf - -C x && mv x/a new", 1 },
		{ "tar", "tar cf ../a.tar a && tar xf ../a.tar && cp -a a new", 1 },   /* over the lower files */
		{ "rm", "rm -rf a many", 0 },
		{ "rm", "chmod -R u+w a && rm -rf a many", 0 },
		{ "find", "find a many -delete", 0 },
	};
	for (size_t i = 0; i < sizeof tool / sizeof tool[0]; i++) {
		char cmd[200];
		fresh();
		snprintf(cmd, sizeof cmd, "cd " OV " && command -v %s > /dev/null || exit 77; %s", tool[i].name, tool[i].run);
		fflush(stdout);
		int st = system(cmd);
		if (st == 77 << 8 || st == 127 << 8) continue;   /* it is not here, or no shell is */
		T(!st, "%s: status %x", tool[i].run, st);
		T(tool[i].makes ? alike(LO "/a", OV "/new") && alike(LO "/a", OV "/a") : !has(OV "/a") && !has(OV "/many"), "%s", tool[i].run);
	}
}

/* one file by two names: what is changed by one is changed by the other */
static void two_names(void)
{
#define ONE OV "/one"
#define TWO OV "/two"
	static const unsigned char acl[] = { 2, 0, 0, 0, /* owner rw, 4242 nothing, group r, mask r, others r */
		1, 0, 6, 0, 255, 255, 255, 255,  2, 0, 0, 0, 0x92, 0x10, 0, 0,  4, 0, 4, 0, 255, 255, 255, 255,
		16, 0, 4, 0, 255, 255, 255, 255,  32, 0, 4, 0, 255, 255, 255, 255 };
	struct stat s;
	fresh();
	put(ONE, "12345");
	MUST(!link(ONE, TWO) && !stranger(ONE) && !stranger(TWO));
	T(!chmod(ONE, 0600) && stranger(ONE) == EACCES && stranger(TWO) == EACCES, "chmod by the first: a stranger gets %d and %d", stranger(ONE), stranger(TWO));
	T(!chown(TWO, 4242, 4242) && !stranger(ONE) && !stranger(TWO), "chown by the second");
	T(!chown(ONE, 0, 0) && stranger(ONE) == EACCES && stranger(TWO) == EACCES, "chown by the first");
	int a = open(ONE, O_RDWR), b = open(TWO, O_RDWR | O_APPEND);
	T(write(a, "1234567890", 10) == 10 && lseek(b, 0, SEEK_END) == 10, "the end by the second: %ld", (long)lseek(b, 0, SEEK_END));
	T(write(b, "x", 1) == 1 && lseek(a, 0, SEEK_END) == 11, "the end by the first: %ld", (long)lseek(a, 0, SEEK_END));
	T(!ftruncate(a, 3) && lseek(b, 0, SEEK_END) == 3 && write(b, "y", 1) == 1 && !strcmp(get(ONE), "123y"), "cut by the first: \"%s\"", get(ONE));
	T(!fchmod(b, 0644) && !stranger(ONE), "fchmod by the second");
	int r = setxattr(TWO, "system.posix_acl_access", acl, sizeof acl, 0);
	if (!r || errno != EOPNOTSUPP) {
		T(!r && stranger(ONE) == EACCES && stranger(TWO) == EACCES, "an ACL by the second");
		T(!removexattr(ONE, "system.posix_acl_access") && !stranger(TWO), "none any more by the first");
	}
	T(!fstat(a, &s) && s.st_nlink == 2 && !unlink(ONE) && !fstat(b, &s) && s.st_nlink == 1, "links: %d", (int)s.st_nlink);
	T(!fchmod(a, 0600) && stranger(TWO) == EACCES, "fchmod by the name that is gone");
	close(a);
	close(b);
	/* opened when it was only below */
	a = open(OV "/a/b/two", O_RDONLY);
	b = open(OV "/a/b/two", O_WRONLY | O_APPEND);
	T(write(b, "!!", 2) == 2 && lseek(a, 0, SEEK_END) == 9, "the end of one opened before the copy: %ld", (long)lseek(a, 0, SEEK_END));
	close(a);
	close(b);
}

/* A directory that went while it was open has nothing in it: not what the lower layer
 * has either, and not what its name has now */
static void went(void)
{
	char b[1024];
	for (int over = 0; over < 2; over++) {
		fresh();
		int full = open(OV "/a/b/full", O_RDONLY | O_DIRECTORY), empty = open(OV "/a/b/c/empty", O_RDONLY | O_DIRECTORY);
		MUST(full >= 0 && empty >= 0 && !unlink(OV "/a/b/full/in"));
		if (over) {
			MUST(!mkdir(OV "/a/d1", 0755) && !mkdir(OV "/a/d2", 0755));
			put(OV "/a/d1/in", "new");
			put(OV "/a/d2/in", "new");
			T(!rename(OV "/a/d1", OV "/a/b/full") && !rename(OV "/a/d2", OV "/a/b/c/empty"), "directories over them");
		} else {
			T(!rmdir(OV "/a/b/full") && !rmdir(OV "/a/b/c/empty"), "rmdir");
		}
		for (int again = 0; again < 2; again++) {
			for (int i = 0; i < 2; i++) {
				int fd = i ? empty : full;
				ENDS(openat(fd, "in", O_RDONLY), ENOENT);
				ENDS(openat(fd, "made", O_CREAT | O_WRONLY, 0644), ENOENT);
				ENDS(mkdirat(fd, "made", 0755), ENOENT);
				ENDS(syscall(SYS_getdents64, fd, b, sizeof b), ENOENT);
			}
			if (!over && !again) {
				MUST(!mkdir(OV "/a/b/full", 0755) && !mkdir(OV "/a/b/c/empty", 0755));
				put(OV "/a/b/full/in", "new");
				put(OV "/a/b/c/empty/in", "new");
			}
		}
		T(!strcmp(names(OV "/a/b/full"), "in ") && !strcmp(get(OV "/a/b/full/in"), "new") && !strcmp(names(OV "/a/b/c/empty"), "in "), "what has the names now");
		close(full);
		close(empty);
	}
}

/* sectors written to the disk that has path, or -1 */
static long long written(const char *path)
{
	char p[64];
	unsigned long long v[7];
	struct stat s;
	if (stat(path, &s)) return -1;
	snprintf(p, sizeof p, "/sys/dev/block/%u:%u/stat", major(s.st_dev), minor(s.st_dev));
	FILE *f = fopen(p, "r");
	int n = f ? fscanf(f, "%llu %llu %llu %llu %llu %llu %llu", v, v + 1, v + 2, v + 3, v + 4, v + 5, v + 6) : 0;
	if (f) fclose(f);
	return n == 7 ? (long long)v[6] : -1;
}

/* An overlay over this one lists every name once, whichever layer of the two has it */
static void stacked(void)
{
	fresh();
	put(OV "/a/b/new", "new");
	MUST(!mkdir(TOP "/ov2", 0755) && !mkdir(TOP "/rw/up2", 0755) && !mkdir(TOP "/rw/work2", 0755));
	T(!mount("ov", TOP "/ov2", "overlay", 0, "lowerdir=" OV ",upperdir=" TOP "/rw/up2,workdir=" TOP "/rw/work2" PLAIN), "mount");
	put(TOP "/ov2/a/b/newer", "newer");
	int n = 0;
	DIR *d = opendir(TOP "/ov2/a/b");
	MUST(d);
	while (n < 99 && readdir(d)) n++;
	closedir(d);
	T(n == 7, "%d names, want 7", n);
	if (n != 7) return;
	T(!strcmp(names(TOP "/ov2/a/b"), "c full new newer two "), "names are %s", names(TOP "/ov2/a/b"));
	T(!strcmp(names(TOP "/ov2"), "a many top way "), "names are %s", names(TOP "/ov2"));
	T(!unlink(TOP "/ov2/a/b/new") && !unlink(TOP "/ov2/a/b/two") && !strcmp(names(TOP "/ov2/a/b"), "c full newer "), "names are %s", names(TOP "/ov2/a/b"));
	T(!strcmp(names(OV "/a/b"), "c full new two "), "names below are %s", names(OV "/a/b"));
}

/* how many of path's first n pages are in memory */
static int cached(const char *path, int n)
{
	unsigned char v[256];
	int in = 0, fd = open(path, O_RDONLY);
	void *m = mmap(NULL, (size_t)n * 4096, PROT_READ, MAP_SHARED, fd, 0);
	MUST(m != MAP_FAILED && n <= (int)sizeof v && !mincore(m, (size_t)n * 4096, v));
	for (int i = 0; i < n; i++) in += v[i] & 1;
	munmap(m, (size_t)n * 4096);
	close(fd);
	return in;
}

/* A copy is on the disk before it has its name: after a crash the file is the old one or
 * all of the new one */
static void kept(void)
{
	fresh();
	sync();
	long long was = written(UP);
	if (was < 0) return;   /* the upper layer is in memory */
	MUST(!chmod(OV "/a/b/c/big", 0600) && has(UP "/a/b/c/big"));
	T(written(UP) - was >= BIG / 512, "%lld sectors are on the disk, the copy has %d", written(UP) - was, BIG / 512);
	/* what is asked of the cache is asked of the layer's file */
	int fd = open(OV "/a/b/c/big", O_RDONLY), in = 0;
	MUST(fd >= 0 && !fsync(fd) && !posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED));
	T(cached(OV "/a/b/c/big", BIG / 4096) < BIG / 4096, "all of it is in memory after POSIX_FADV_DONTNEED");
	MUST(!readahead(fd, 0, BIG));
	for (int i = 0; i < 200 && (in = cached(OV "/a/b/c/big", BIG / 4096)) < BIG / 4096; i++) usleep(10000);
	T(in == BIG / 4096, "%d pages of %d are in memory after readahead", in, BIG / 4096);
	close(fd);
}

/* tasks at once: each makes something in the same directory, or writes to the same
 * file, while another reads the big one, which is never to be seen half */
static void at_once(void)
{
	enum { TASKS = 6 };
	int *go = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	for (int round = 0; round < 40 && !fails; round++) {
		fresh();
		*go = 0;
		pid_t p[TASKS];
		fflush(stdout);
		for (int i = 0; i < TASKS; i++) {
			if ((p[i] = fork())) continue;
			char n[96], b[4096];
			int bad = 0, fd;
			__atomic_add_fetch(go, 1, __ATOMIC_SEQ_CST);
			while (__atomic_load_n(go, __ATOMIC_SEQ_CST) <= TASKS) sched_yield();
			snprintf(n, sizeof n, OV "/a/b/c/new%d", i);
			if (i == 0) bad = mkdir(n, 0755) != 0;
			else if (i == 1) { fd = open(n, O_CREAT | O_EXCL | O_WRONLY, 0644); bad = fd < 0 || write(fd, "1", 1) != 1; }
			else if (i == 5) {
				for (int k = 0; k < 6 && !bad; k++) {
					long at = 0, r;
					fd = open(OV "/a/b/c/big", O_RDONLY);
					while ((r = read(fd, b, sizeof b)) > 0) for (long j = 0; j < r; j++, at++) bad |= at < BIG && b[j] != pattern((int)at);
					bad |= at < BIG;
					close(fd);
				}
			} else {
				fd = open(OV "/a/b/c/big", O_WRONLY | O_APPEND);
				bad = fd < 0 || write(fd, "+", 1) != 1;
			}
			_exit(bad ? 10 + i : 0);
		}
		while (__atomic_load_n(go, __ATOMIC_SEQ_CST) < TASKS) sched_yield();
		__atomic_add_fetch(go, 1, __ATOMIC_SEQ_CST);
		for (int i = 0; i < TASKS; i++) {
			int st = 1;
			waitpid(p[i], &st, 0);
			T(!st, "round %d, task %d: %x", round, i, st);
		}
		struct stat s;
		T(!stat(OV "/a/b/c/big", &s) && s.st_size == BIG + 3 && s.st_uid == 34, "round %d: big has %ld", round, (long)s.st_size);
		T(has(OV "/a/b/c/new0") && has(OV "/a/b/c/new1"), "round %d: %s", round, names(OV "/a/b/c"));
		above(3);
	}
}

int main(int argc, char **argv)
{
	static const struct { const char *name; void (*fn)(void); } cases[] = {
		{ "seen", seen }, { "made", made }, { "changed", changed }, { "removed", removed }, { "renamed", renamed }, { "numbers", numbers }, { "tools", tools }, { "two names", two_names }, { "went", went }, { "stacked", stacked }, { "kept", kept }, { "at once", at_once },
	};
	int bad = 0, n = (int)(sizeof cases / sizeof cases[0]);
	setvbuf(stdout, NULL, _IOLBF, 0);
	umask(0);
	if (argc > 2) {
		disk = argv[2];
		low_disk = strcmp(argv[1], "upper") != 0;
		up_disk = strcmp(argv[1], "lower") != 0;
	}
	mkdir(TOP, 0755);
	for (int i = 0; i < n; i++) {
		what = cases[i].name;
		pid_t p = fork();
		if (!p) {
			MUST(!unshare(CLONE_NEWNS) && !mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) && !mount("t", TOP, "tmpfs", 0, NULL));
			lower();
			cases[i].fn();
			fflush(stdout);
			_exit(fails != 0);
		}
		int st = 1;
		waitpid(p, &st, 0);
		if (st) { bad++; printf("FAIL %s: status %x\n", what, st); }
	}
	rmdir(TOP);
	printf(bad ? "FAIL: %d of %d\n" : "OK\n", bad, n);
	return bad != 0;
}
