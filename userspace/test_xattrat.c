/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* setxattrat, getxattrat, listxattrat and removexattrat (Linux 6.13). Each is
 * asked what the older call of its form is asked, on the same file, and has to
 * answer the same: by path, by a link itself, by a descriptor. Then what only
 * they have: a path from a directory's descriptor, AT_EMPTY_PATH with "", with
 * NULL and for the cwd, and the struct that may grow. As root, in /tmp or in the
 * directory given. A kernel without the calls: SKIP. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <unistd.h>

#ifndef __mips__
#define NR0 0
#else
#define NR0 4000
#endif
#define NR_SETXATTRAT    (NR0 + 463)
#define NR_GETXATTRAT    (NR0 + 464)
#define NR_LISTXATTRAT   (NR0 + 465)
#define NR_REMOVEXATTRAT (NR0 + 466)

struct args { uint64_t value; uint32_t size, flags; uint64_t newer; };
#define VER0 16

static int bad;

static long setat(int d, const char *p, int at, const char *n, const void *v, uint32_t s, uint32_t fl)
{
	struct args a = { (uintptr_t)v, s, fl, 0 };
	return syscall(NR_SETXATTRAT, d, p, at, n, &a, (size_t)VER0);
}
static long getat(int d, const char *p, int at, const char *n, void *v, uint32_t s)
{
	struct args a = { (uintptr_t)v, s, 0, 0 };
	return syscall(NR_GETXATTRAT, d, p, at, n, &a, (size_t)VER0);
}
static long listat(int d, const char *p, int at, char *l, size_t s) { return syscall(NR_LISTXATTRAT, d, p, at, l, s); }
static long removeat(int d, const char *p, int at, const char *n) { return syscall(NR_REMOVEXATTRAT, d, p, at, n); }

/* r and errno as one number: the result, or -errno */
static long res(long r) { return r < 0 ? -errno : r; }

static void is(const char *what, long got, long want)
{
	if (got == want) return;
	printf("FAIL %s: %ld, not %ld\n", what, got, want);
	bad = 1;
}

/* the forms of the older calls and what they are here */
enum { PATH, LINK, FD };
static const char *const form[] = { "path", "link itself", "descriptor" };
struct target { int how, fd; const char *path; };

static long old_set(const struct target *t, const char *n, const void *v, size_t s, int fl)
{
	return t->how == PATH ? setxattr(t->path, n, v, s, fl) : t->how == LINK ? lsetxattr(t->path, n, v, s, fl)
	     : fsetxattr(t->fd, n, v, s, fl);
}
static long old_get(const struct target *t, const char *n, void *v, size_t s)
{
	return t->how == PATH ? getxattr(t->path, n, v, s) : t->how == LINK ? lgetxattr(t->path, n, v, s)
	     : fgetxattr(t->fd, n, v, s);
}
static long old_list(const struct target *t, char *l, size_t s)
{
	return t->how == PATH ? listxattr(t->path, l, s) : t->how == LINK ? llistxattr(t->path, l, s) : flistxattr(t->fd, l, s);
}
static long old_remove(const struct target *t, const char *n)
{
	return t->how == PATH ? removexattr(t->path, n) : t->how == LINK ? lremovexattr(t->path, n) : fremovexattr(t->fd, n);
}
static int dfd_of(const struct target *t) { return t->how == FD ? t->fd : AT_FDCWD; }
static int at_of(const struct target *t) { return t->how == FD ? AT_EMPTY_PATH : t->how == LINK ? AT_SYMLINK_NOFOLLOW : 0; }

static void same(const char *what, const struct target *t, const char *n, long old, long new)
{
	if (old == new) return;
	printf("FAIL %s, %s %s, \"%.24s\": the older call %ld, this one %ld\n", what, form[t->how], t->path ? t->path : "", n, old, new);
	bad = 1;
}

/* every call in both ways, the state put back in between */
static void compare(const struct target *t)
{
	char longname[300] = "user.";
	memset(longname + 5, 'x', 294);
	const char *const names[] = { "user.a", "user.none", "trusted.t", "security.s", "system.nothing", "plain", "", longname };
	char a[64], b[64];
	int d = dfd_of(t), at = at_of(t);
	for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++) {
		const char *n = names[i];
		static const int fl[] = { 0, XATTR_CREATE, XATTR_REPLACE, XATTR_CREATE | XATTR_REPLACE, 4 };
		for (unsigned k = 0; k < sizeof fl / sizeof fl[0]; k++)
			for (int there = 0; there < 2; there++) {
				old_remove(t, n);
				if (there) old_set(t, n, "was", 3, 0);
				long o = res(old_set(t, n, "value", 5, fl[k]));
				old_remove(t, n);
				if (there) old_set(t, n, "was", 3, 0);
				same("set", t, n, o, res(setat(d, t->path ? t->path : "", at, n, "value", 5, fl[k])));
			}
		old_set(t, n, "value", 5, 0);
		memset(a, 0, sizeof a); memset(b, 0, sizeof b);
		same("get", t, n, res(old_get(t, n, a, sizeof a)), res(getat(d, t->path ? t->path : "", at, n, b, sizeof b)));
		if (memcmp(a, b, sizeof a)) { printf("FAIL get, %s: another value\n", form[t->how]); bad = 1; }
		same("get size", t, n, res(old_get(t, n, NULL, 0)), res(getat(d, t->path ? t->path : "", at, n, NULL, 0)));
		same("get in too little room", t, n, res(old_get(t, n, a, 2)), res(getat(d, t->path ? t->path : "", at, n, b, 2)));
		same("get to a bad place", t, n, res(old_get(t, n, (void *)8, 64)), res(getat(d, t->path ? t->path : "", at, n, (void *)8, 64)));
		char la[512], lb[512];
		memset(la, 0, sizeof la); memset(lb, 0, sizeof lb);
		same("list", t, n, res(old_list(t, la, sizeof la)), res(listat(d, t->path ? t->path : "", at, lb, sizeof lb)));
		if (memcmp(la, lb, sizeof la)) { printf("FAIL list, %s: other names\n", form[t->how]); bad = 1; }
		same("list size", t, n, res(old_list(t, NULL, 0)), res(listat(d, t->path ? t->path : "", at, NULL, 0)));
		long o = res(old_remove(t, n));
		old_set(t, n, "value", 5, 0);
		same("remove", t, n, o, res(removeat(d, t->path ? t->path : "", at, n)));
		same("remove again", t, n, res(old_remove(t, n)), res(removeat(d, t->path ? t->path : "", at, n)));
	}
	same("set a bad value", t, "user.a", res(old_set(t, "user.a", (void *)8, 5, 0)),
	     res(setat(d, t->path ? t->path : "", at, "user.a", (void *)8, 5, 0)));
	same("set 65537 bytes", t, "user.a", res(old_set(t, "user.a", a, 65537, 0)),
	     res(setat(d, t->path ? t->path : "", at, "user.a", a, 65537, 0)));
}

static void by_directory(int dir)
{
	char b[64] = "";
	is("set below a directory's descriptor", res(setat(dir, "f", 0, "user.a", "abc", 3, 0)), 0);
	is("get below it", res(getat(dir, "f", 0, "user.a", b, sizeof b)), 3);
	is("the value", memcmp(b, "abc", 3), 0);
	is("the cwd's own file is another", res(getat(AT_FDCWD, "f", 0, "user.a", b, sizeof b)), -ENOENT);
	is("list below it", res(listat(dir, "f", 0, b, sizeof b)), 7);
	is("remove below it", res(removeat(dir, "f", 0, "user.a")), 0);
	is("removed", res(getat(dir, "f", 0, "user.a", b, sizeof b)), -ENODATA);
	is("a link is followed", res(setat(dir, "l", 0, "user.a", "abc", 3, 0)), 0);
	is("and its file has it", res(getat(dir, "f", 0, "user.a", b, sizeof b)), 3);
	is("the link itself takes no user.*", res(setat(dir, "l", AT_SYMLINK_NOFOLLOW, "user.a", "x", 1, 0)), -EPERM);
	is("the link itself takes trusted.*", res(setat(dir, "l", AT_SYMLINK_NOFOLLOW, "trusted.l", "xy", 2, 0)), 0);
	is("which its file has not", res(getat(dir, "l", 0, "trusted.l", b, sizeof b)), -ENODATA);
	is("a path with AT_EMPTY_PATH", res(getat(dir, "f", AT_EMPTY_PATH, "user.a", b, sizeof b)), 3);

	int f = openat(dir, "f", O_RDONLY);
	is("\"\" and AT_EMPTY_PATH: the file", res(getat(f, "", AT_EMPTY_PATH, "user.a", b, sizeof b)), 3);
	is("NULL and AT_EMPTY_PATH: the file", res(getat(f, NULL, AT_EMPTY_PATH, "user.a", b, sizeof b)), 3);
	is("set through it", res(setat(f, NULL, AT_EMPTY_PATH, "user.b", "bb", 2, 0)), 0);
	is("remove through it", res(removeat(f, "", AT_EMPTY_PATH, "user.b")), 0);
	is("\"\" without the flag", res(getat(f, "", 0, "user.a", b, sizeof b)), -ENOENT);
	is("NULL without the flag", res(getat(f, NULL, 0, "user.a", b, sizeof b)), -EFAULT);
	is("a path below a file", res(getat(f, "x", 0, "user.a", b, sizeof b)), -ENOTDIR);
	close(f);

	is("fchdir", fchdir(dir), 0);
	is("the cwd: set", res(setat(AT_FDCWD, "", AT_EMPTY_PATH, "user.cwd", "here", 4, 0)), 0);
	is("the cwd: get", res(getat(AT_FDCWD, NULL, AT_EMPTY_PATH, "user.cwd", b, sizeof b)), 4);
	is("it is the directory", res(getat(dir, "", AT_EMPTY_PATH, "user.cwd", b, sizeof b)), 4);
	/* Linux 7.3 sets and reads one of the cwd this way, and says EBADF to a remove */
	long r = res(removeat(AT_FDCWD, "", AT_EMPTY_PATH, "user.cwd"));
	if (r != -EBADF) is("the cwd: remove", r, 0);
	else is("removexattr of the cwd", res(removexattr(".", "user.cwd")), 0);
	is("and it is gone", res(getat(dir, "", AT_EMPTY_PATH, "user.cwd", b, sizeof b)), -ENODATA);
	is("chdir back", chdir("/"), 0);

	is("no such descriptor", res(getat(999, "f", 0, "user.a", b, sizeof b)), -EBADF);
	is("no such descriptor, empty", res(getat(999, "", AT_EMPTY_PATH, "user.a", b, sizeof b)), -EBADF);
	is("no such file", res(getat(dir, "none", 0, "user.a", b, sizeof b)), -ENOENT);
	static const int badflag[] = { 1, AT_REMOVEDIR, AT_SYMLINK_FOLLOW, AT_NO_AUTOMOUNT, 0x8000 };
	for (unsigned i = 0; i < sizeof badflag / sizeof badflag[0]; i++) {
		is("a flag that is none: set", res(setat(dir, "f", badflag[i], "user.a", "x", 1, 0)), -EINVAL);
		is("a flag that is none: get", res(getat(dir, "f", badflag[i], "user.a", b, sizeof b)), -EINVAL);
		is("a flag that is none: list", res(listat(dir, "f", badflag[i], b, sizeof b)), -EINVAL);
		is("a flag that is none: remove", res(removeat(dir, "f", badflag[i], "user.a")), -EINVAL);
	}
}

/* the struct by its size: the first version, a newer one, too small, too big */
static void struct_size(int dir)
{
	static const struct { size_t size; uint64_t newer; long want; const char *what; } c[] = {
		{ 0, 0, -EINVAL, "no struct at all" }, { VER0 - 1, 0, -EINVAL, "a byte short" }, { VER0, 7, 3, "the first version" },
		{ VER0 + 8, 0, 3, "a newer one, its field 0" }, { VER0 + 8, 7, -E2BIG, "a newer one that asks for more" } };
	static char page[8192] __attribute__((aligned(16)));
	char b[8];
	is("prepare", res(setat(dir, "f", 0, "user.a", "abc", 3, 0)), 0);
	for (unsigned i = 0; i < sizeof c / sizeof c[0]; i++) {
		struct args a = { (uintptr_t)b, sizeof b, 0, c[i].newer };
		is(c[i].what, res(syscall(NR_GETXATTRAT, dir, "f", 0, "user.a", &a, c[i].size)), c[i].want);
		struct args s = { (uintptr_t)"abc", 3, 0, c[i].newer };
		is(c[i].what, res(syscall(NR_SETXATTRAT, dir, "f", 0, "user.a", &s, c[i].size)), c[i].want < 0 ? c[i].want : 0);
	}
	struct args *big = (struct args *)page;
	*big = (struct args){ (uintptr_t)b, sizeof b, 0, 0 };
	long ps = sysconf(_SC_PAGESIZE);
	is("a page of it, zeros", res(syscall(NR_GETXATTRAT, dir, "f", 0, "user.a", big, (size_t)ps)), 3);
	is("more than a page", res(syscall(NR_GETXATTRAT, dir, "f", 0, "user.a", big, (size_t)ps + 1)), -E2BIG);
	page[ps - 1] = 1;
	is("a page of it, the last byte set", res(syscall(NR_GETXATTRAT, dir, "f", 0, "user.a", big, (size_t)ps)), -E2BIG);
	is("a struct nowhere", res(syscall(NR_GETXATTRAT, dir, "f", 0, "user.a", (void *)8, (size_t)VER0)), -EFAULT);
	struct args fl = { (uintptr_t)b, sizeof b, XATTR_CREATE, 0 };
	is("get takes no flags", res(syscall(NR_GETXATTRAT, dir, "f", 0, "user.a", &fl, (size_t)VER0)), -EINVAL);
}

static void read_only(const char *base)
{
	char ro[300], b[8];
	snprintf(ro, sizeof ro, "%s.ro", base);
	if (mkdir(ro, 0755) || mount(base, ro, NULL, MS_BIND, NULL) || mount(NULL, ro, NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL)) {
		printf("FAIL a read-only bind: errno %d\n", errno);
		bad = 1;
		return;
	}
	int dir = open(ro, O_RDONLY | O_DIRECTORY), f = openat(dir, "f", O_RDONLY);
	is("read-only: set", res(setat(dir, "f", 0, "user.a", "x", 1, 0)), -EROFS);
	is("read-only: set by descriptor", res(setat(f, "", AT_EMPTY_PATH, "user.a", "x", 1, 0)), -EROFS);
	is("read-only: remove", res(removeat(dir, "f", 0, "user.a")), -EROFS);
	is("read-only: remove by descriptor", res(removeat(f, "", AT_EMPTY_PATH, "user.a")), -EROFS);
	is("read-only: get", res(getat(dir, "f", 0, "user.a", b, sizeof b)), 3);
	close(f);
	close(dir);
	if (umount(ro)) { printf("FAIL umount: errno %d\n", errno); bad = 1; }
	rmdir(ro);
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	if (listat(AT_FDCWD, "/", 0, NULL, 0) < 0 && errno == ENOSYS) { puts("SKIP: this kernel has no listxattrat"); return 0; }
	char base[200], p[300], l[300];
	snprintf(base, sizeof base, "%s/xattrat.%d", argc > 1 ? argv[1] : "/tmp", (int)getpid());
	snprintf(p, sizeof p, "%s/f", base);
	snprintf(l, sizeof l, "%s/l", base);
	if (mkdir(base, 0755) || chdir("/")) { perror(base); return 1; }
	int dir = open(base, O_RDONLY | O_DIRECTORY), f = open(p, O_RDWR | O_CREAT, 0644);
	if (dir < 0 || f < 0 || symlink("f", l)) { perror("prepare"); return 1; }
	struct target t[] = { { PATH, -1, p }, { PATH, -1, l }, { PATH, -1, base }, { LINK, -1, l }, { LINK, -1, p }, { FD, f, NULL }, { FD, dir, NULL },
	                      { PATH, -1, "/nowhere/f" }, { FD, 999, NULL } };
	for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) compare(&t[i]);
	by_directory(dir);
	struct_size(dir);
	read_only(base);
	int op = open(p, O_PATH);
	char b[8];
	is("get through an O_PATH descriptor", res(getat(op, "", AT_EMPTY_PATH, "user.a", b, sizeof b)), -EBADF);
	is("set through one", res(setat(op, "", AT_EMPTY_PATH, "user.a", "abc", 3, 0)), -EBADF);
	is("fgetxattr on one", res(fgetxattr(op, "user.a", b, sizeof b)), -EBADF);
	close(op);
	close(f);
	close(dir);
	unlink(p);
	unlink(l);
	rmdir(base);
	puts(bad ? "FAIL" : "OK");
	return bad;
}
