/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What a held directory (a descriptor's, or the current one) does in the corners:
 * removed, at the root of a mount and on past it with "..", opened with O_PATH, under
 * the names /proc/self/fd/N/x and /proc/self/cwd/x, after a chroot into it, with a
 * link that leads nowhere yet, in directories a filesystem makes up as it is asked,
 * as the place a program is started from, something is mounted on or bound from, and
 * what is left of the old root after a pivot_root. test_heldplace has the plain calls. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
static const char *what;
#define T(c, ...) do { if (!(c)) { int e = errno; printf("FAIL %s, line %d: ", what, __LINE__); printf(__VA_ARGS__); printf(" (errno %d)\n", e); fails++; } } while (0)
#define MUST(c) do { if (!(c)) { printf("FAIL %s: preparing line %d errno %d\n", what, __LINE__, errno); fflush(stdout); _exit(1); } } while (0)
#define ENDS(call, want) do { errno = 0; long r_ = (long)(call); T(r_ < 0 && errno == (want), "%s: %ld, want errno %d", #call, r_, want); } while (0)

#define TOP "/tmp/heldways"
#define DIRF (O_RDONLY | O_DIRECTORY)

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

/* does name from dir lead to the same file as fd */
static int leads(int dir, const char *name, int fd)
{
	struct stat a, b;
	return !fstatat(dir, name, &a, 0) && !fstat(fd, &b) && a.st_ino == b.st_ino && a.st_dev == b.st_dev;
}

static int has(int dir, const char *name) { struct stat s; return !fstatat(dir, name, &s, AT_SYMLINK_NOFOLLOW); }

static int opened(const char *path, int flags)
{
	int fd = open(path, flags);
	MUST(fd >= 0);
	return fd;
}

static void tmpfs(const char *path) { MUST(!mkdir(path, 0755) || errno == EEXIST); MUST(!mount("t", path, "tmpfs", 0, NULL)); }

/* TOP/p/a, held and then covered by a mount on TOP/p, which gets one of its own there */
static int covered(int flags, int stand)
{
	MUST(!mkdir(TOP "/p", 0755) && !mkdir(TOP "/p/a", 0755) && !mkdir(TOP "/p/a/sub", 0755));
	int d = opened(TOP "/p/a", DIRF), h = opened(TOP "/p/a", flags);
	put(d, "file", "held");
	put(d, "sub/in", "held");
	close(d);
	if (stand) MUST(!chdir(TOP "/p/a"));
	tmpfs(TOP "/p");
	MUST(!mkdir(TOP "/p/a", 0755) && !mkdir(TOP "/p/a/sub", 0755));
	d = opened(TOP "/p/a", DIRF);
	put(d, "file", "other");
	put(d, "sub/in", "other");
	close(d);
	return h;
}

static void removed(void)
{
	MUST(!mkdir(TOP "/q", 0755) && !mkdir(TOP "/q/r", 0755));
	int up = opened(TOP "/q", DIRF), d = opened(TOP "/q/r", DIRF);
	put(up, "f", "f");
	MUST(!chdir(TOP "/q/r") && !rmdir(TOP "/q/r") && !mkdir(TOP "/q/r", 0755));   /* and another by its name */
	int two = opened(TOP "/q/r", DIRF);
	put(two, "new", "new");
	int from[2] = { d, AT_FDCWD };
	for (int i = 0; i < 2; i++) {
		int at = from[i];
		ENDS(openat(at, "new", O_RDONLY), ENOENT);
		ENDS(openat(at, "x", O_CREAT | O_WRONLY, 0644), ENOENT);
		ENDS(mkdirat(at, "x", 0755), ENOENT);
		ENDS(symlinkat("y", at, "x"), ENOENT);
		ENDS(mknodat(at, "x", S_IFIFO | 0644, 0), ENOENT);
		ENDS(linkat(up, "f", at, "x", 0), ENOENT);
		ENDS(renameat(up, "f", at, "x"), ENOENT);
		ENDS(unlinkat(at, "new", 0), ENOENT);
		T(leads(at, ".", d), ". is another directory");
		T(leads(at, "..", up), ".. is not where it was");
		T(!strcmp(get(at, "../f"), "f"), "../f reads \"%s\"", get(at, "../f"));
		int o = openat(at, ".", DIRF);
		T(o >= 0 && leads(o, ".", d), "open of .");
		close(o);
	}
	T(has(two, "new") && !has(two, "x"), "the new directory was changed");
	struct sockaddr_un a = { .sun_family = AF_UNIX, .sun_path = "s" };
	ENDS(bind(socket(AF_UNIX, SOCK_STREAM, 0), (struct sockaddr *)&a, sizeof a), ENOENT);
}

static void dotdot(void)
{
	int top = opened(TOP, DIRF);
	tmpfs(TOP "/m");
	MUST(!mkdir(TOP "/n", 0755) && !mkdir(TOP "/n/k", 0755));
	int d = opened(TOP "/m", DIRF), nk = opened(TOP "/n", DIRF);
	T(leads(d, "..", top), ".. of a mount's root");
	MUST(!mount(TOP "/m", TOP "/n/k", NULL, MS_MOVE, NULL));
	T(leads(d, "..", nk), ".. of it once it was moved");
	T(leads(d, "../..", top), "../.. of it once it was moved");
	MUST(!mkdirat(d, "i", 0755));
	int i = openat(d, "i", DIRF);
	MUST(!umount2(TOP "/n/k", MNT_DETACH));
	T(leads(d, "..", d), ".. of a root that is mounted nowhere");
	T(leads(i, "../..", d), "../.. in a tree that is mounted nowhere");
	T(!mkdirat(i, "new", 0755) && has(d, "i/new"), "mkdirat there");
	T(!mkdirat(i, "../new", 0755) && has(d, "new"), "mkdirat with .. there");

	/* a bind's root goes on where the bind is */
	MUST(!mkdir(TOP "/x", 0755) && !mkdir(TOP "/x/y", 0755) && !mkdir(TOP "/x/y/z", 0755) && !mkdir(TOP "/b", 0755));
	MUST(!mount(TOP "/x/y", TOP "/b", NULL, MS_BIND, NULL));
	int b = opened(TOP "/b", DIRF), bz = opened(TOP "/b/z", DIRF), xy = opened(TOP "/x/y", DIRF), x = opened(TOP "/x", DIRF);
	T(leads(b, "..", top) && leads(bz, "../..", top), ".. of a bind's root");
	T(leads(xy, "..", x), ".. of the directory it shows");
	T(!fchdir(bz) && leads(AT_FDCWD, "../..", top), "the same from the current directory");
}

static void opath(void)
{
	int d = covered(O_PATH | O_DIRECTORY, 0);
	T(!strcmp(get(d, "file"), "held"), "openat reads \"%s\"", get(d, "file"));
	T(!mkdirat(d, "m", 0755) && has(d, "m") && access(TOP "/p/a/m", F_OK), "mkdirat");
	T(!fchmodat(d, "file", 0600, 0) && !unlinkat(d, "m", AT_REMOVEDIR), "fchmodat and unlinkat");
	T(!fchdir(d) && !strcmp(get(AT_FDCWD, "file"), "held"), "after fchdir \"%s\"", get(AT_FDCWD, "file"));
	int s = openat(d, "sub", O_PATH | O_DIRECTORY);
	T(!strcmp(get(s, "in"), "held") && !strcmp(get(s, "../file"), "held"), "from one opened from it");
	int f = openat(d, "file", O_PATH);
	ENDS(openat(f, "x", O_RDONLY), ENOTDIR);
}

static void by_proc(void)
{
	int d = covered(DIRF, 1);
	char p[64], q[96];
	for (int i = 0; i < 2; i++) {
		if (i) snprintf(p, sizeof p, "/proc/self/cwd");
		else snprintf(p, sizeof p, "/proc/self/fd/%d", d);
		T(leads(AT_FDCWD, p, d), "%s", p);
		snprintf(q, sizeof q, "%s/file", p);
		T(!strcmp(get(AT_FDCWD, q), "held"), "%s reads \"%s\"", q, get(AT_FDCWD, q));
		snprintf(q, sizeof q, "%s/sub/../file", p);
		T(!strcmp(get(AT_FDCWD, q), "held"), "%s reads \"%s\"", q, get(AT_FDCWD, q));
		snprintf(q, sizeof q, "%s/m%d", p, i);
		T(!mkdir(q, 0755) && has(d, i ? "m1" : "m0"), "mkdir %s", q);
		snprintf(q, sizeof q, "%s/../a/file", p);   /* ".." goes into what is mounted on the place it comes to */
		T(!strcmp(get(AT_FDCWD, q), "other"), "%s reads \"%s\"", q, get(AT_FDCWD, q));
	}
	/* a child's, by its number */
	pid_t c = fork();
	if (!c) { pause(); _exit(0); }
	snprintf(p, sizeof p, "/proc/%d/cwd/file", (int)c);
	T(!strcmp(get(AT_FDCWD, p), "held"), "%s reads \"%s\"", p, get(AT_FDCWD, p));
	kill(c, 9);
	waitpid(c, NULL, 0);
}

static void rooted(void)
{
	int d = covered(DIRF, 1);
	int s = openat(d, "sub", DIRF);
	T(!chroot("sub") && !chdir("/") && !strcmp(get(AT_FDCWD, "/in"), "held"), "chroot into it: \"%s\"", get(AT_FDCWD, "/in"));
	T(leads(AT_FDCWD, "/..", s) && leads(AT_FDCWD, "../..", s), ".. leaves the root");
	T(!strcmp(get(d, "file"), "held") && !strcmp(get(d, "sub/../in"), "held"), "a descriptor from before");
	T(!strcmp(get(s, "in"), "held") && leads(s, "..", s), "a descriptor on the root");
	T(!mkdir("/dir", 0755) && has(s, "dir"), "mkdir in the new root");
}

/* a root on a mount that is taken away: it is all that holds it */
static void rooted_lazily(void)
{
	tmpfs(TOP "/m");
	MUST(!mkdir(TOP "/m/dir", 0755));
	int d = opened(TOP "/m", DIRF);
	put(d, "file", "held");
	put(d, "dir/in", "held");
	MUST(!umount2(TOP "/m", MNT_DETACH) && !fchdir(d));
	T(!chroot("."), "chroot");
	close(d);
	MUST(!chdir("/dir"));
	T(!strcmp(get(AT_FDCWD, "/file"), "held") && !strcmp(get(AT_FDCWD, "in"), "held"), "names in it");
	T(!chdir("/") && !mkdir("/new", 0755) && has(AT_FDCWD, "new") && has(AT_FDCWD, "/dir/../new"), "mkdir in it");
	pid_t p = fork();
	if (!p) _exit(strcmp(get(AT_FDCWD, "/dir/in"), "held") != 0);
	int st = 1;
	waitpid(p, &st, 0);
	T(!st, "a child");
}

static void dangling(void)
{
	int d = covered(DIRF, 0);
	MUST(!symlinkat("made", d, "l") && !symlinkat("sub/deep", d, "l2") && !symlinkat(TOP "/p/abs", d, "l3"));
	int fd = openat(d, "l", O_CREAT | O_WRONLY, 0644);
	T(fd >= 0 && has(d, "made") && access(TOP "/p/a/made", F_OK), "through a link");
	close(fd);
	fd = openat(d, "l2", O_CREAT | O_WRONLY, 0644);
	T(fd >= 0 && has(d, "sub/deep") && access(TOP "/p/a/sub/deep", F_OK), "through a link into a directory of it");
	close(fd);
	fd = openat(d, "l3", O_CREAT | O_WRONLY, 0644);
	T(fd >= 0 && !access(TOP "/p/abs", F_OK), "through an absolute link");
	close(fd);
	ENDS(openat(d, "l", O_CREAT | O_EXCL | O_WRONLY, 0644), EEXIST);
	ENDS(renameat(d, "sub", d, "sub/x"), EINVAL);
	MUST(!mkdirat(d, "sub/e", 0755));
	ENDS(renameat(d, "sub", d, "sub/e/x"), EINVAL);
	int s = openat(d, "sub/e", DIRF);
	ENDS(renameat(d, "sub", s, "x"), EINVAL);
	T(!renameat(d, "file", s, "moved") && has(d, "sub/e/moved") && !has(d, "file"), "renameat from one to another");
	T(!linkat(s, "moved", d, "back", 0) && !strcmp(get(d, "back"), "held"), "linkat from one to another");
}

static void generated(void)
{
	int root = opened("/proc", DIRF), me = opened("/proc/self", DIRF), fds = opened("/proc/self/fd", DIRF);
	int f = opened("/proc/self/status", O_RDONLY);
	char n[16];
	snprintf(n, sizeof n, "%d", f);
	T(leads(me, "..", root), ".. of /proc/self");
	T(!fchdir(me) && has(AT_FDCWD, "status") && leads(AT_FDCWD, "..", root), "standing in /proc/self");
	tmpfs("/proc");
	int over = opened("/proc", DIRF);
	T(has(me, "status") && has(AT_FDCWD, "status") && has(root, "version"), "names of it with /proc mounted over");
	T(has(me, "task/../status"), "a name and back");
	T(leads(me, "..", over), ".. goes into what is mounted there");
	T(leads(fds, n, f), "fd/%s of a held fd", n);
	T(!has(over, "status"), "the wrong place");
	MUST(!fchdir(over) && !umount2("/proc", MNT_DETACH));

	if (mkdir(TOP "/cg", 0755) || mount("c", TOP "/cg", "cgroup2", 0, NULL)) return;
	char g[64], g2[80];
	snprintf(g, sizeof g, TOP "/cg/held%d", (int)getpid());
	MUST(!mkdir(g, 0755));
	int d = opened(g, DIRF);
	MUST(!chdir(g));
	tmpfs(TOP "/cg");
	MUST(!mkdir(g, 0755));
	T(has(d, "cgroup.procs") && has(AT_FDCWD, "cgroup.procs"), "a cgroup's file");
	T(!mkdirat(d, "one", 0755) && has(d, "one/cgroup.procs") && !unlinkat(d, "one", AT_REMOVEDIR) && !has(d, "one"), "a cgroup made in it");
	T(!mkdir("two", 0755) && has(d, "two/cgroup.procs") && !rmdir("two"), "a cgroup made in the current directory");
	over = opened(TOP "/cg", DIRF);
	T(leads(d, "..", over), ".. of a cgroup goes into what is mounted there");
	close(over);
	snprintf(g2, sizeof g2, "%s/one", g);
	T(access(g2, F_OK), "made in the wrong place");
	T(!rmdir(g) && !umount2(TOP "/cg", 0), "the cover goes");
	T(!unlinkat(AT_FDCWD, g, AT_REMOVEDIR), "rmdir of the held cgroup");
	ENDS(mkdirat(d, "three", 0755), ENOENT);
}

static void overlay(void)
{
	MUST(!mkdir(TOP "/lo", 0755) && !mkdir(TOP "/lo/dir", 0755) && !mkdir(TOP "/lo/dir/deep", 0755) && !mkdir(TOP "/up", 0755) &&
	     !mkdir(TOP "/wk", 0755) && !mkdir(TOP "/ov", 0755) && !mkdir(TOP "/ov2", 0755));
	int lo = opened(TOP "/lo", DIRF);
	put(lo, "dir/file", "held");
	put(lo, "dir/deep/in", "held");
	if (mount("o", TOP "/ov", "overlay", 0, "lowerdir=" TOP "/lo,upperdir=" TOP "/up,workdir=" TOP "/wk")) return;
	int root = opened(TOP "/ov", DIRF), d = opened(TOP "/ov/dir", DIRF), e = opened(TOP "/ov/dir/deep", DIRF);
	MUST(!chdir(TOP "/ov/dir/deep"));
	/* the place of a mount is the directory stood in */
	T(!mount("t", ".", "tmpfs", 0, NULL), "a mount on the current directory");
	T(!has(root, "dir/deep/in") && has(AT_FDCWD, "in"), "it is on another");
	T(!umount2(TOP "/ov/dir/deep", 0) && has(root, "dir/deep/in"), "and taken off by its path");
	T(!mount(".", TOP "/ov2", NULL, MS_BIND, NULL) && !access(TOP "/ov2/in", F_OK), "a bind of the current directory");
	T(!umount2(TOP "/ov2", 0), "umount of the bind");
	tmpfs(TOP "/ov");
	T(!strcmp(get(d, "file"), "held") && !strcmp(get(e, "in"), "held") && !strcmp(get(AT_FDCWD, "in"), "held"), "names with it mounted over");
	/* the first change copies the directories up, and they are the same ones still */
	T(!mkdirat(d, "first", 0755) && has(d, "first") && has(root, "dir/first"), "mkdirat in a directory of the lower layer");
	T(!mkdirat(e, "new", 0755) && has(e, "new") && has(AT_FDCWD, "new") && has(root, "dir/deep/new"), "mkdirat in one below it");
	T(!mkdir("new2", 0755) && has(e, "new2") && has(d, "deep/new2"), "mkdir in it, stood in");
	T(!fchmodat(d, "file", 0600, 0) && !unlinkat(d, "file", 0) && !has(d, "file") && !has(root, "dir/file"), "unlinkat");
	T(has(lo, "dir/file"), "the lower layer was changed");
	T(has(e, "../first") && has(AT_FDCWD, "../first"), ".. from it");
	T(!has(AT_FDCWD, TOP "/ov/dir"), "made in the wrong place");
}

/* as the interpreter of a script: does its name lead to it */
static int interpreter(const char *name) { return !strncmp(get(AT_FDCWD, name), "#!", 2) ? 42 : 43; }

static int runs(int d, const char *path, char *const argv[])
{
	fflush(stdout);
	pid_t p = fork();
	int st = 0;
	if (!p) {
		if (d == AT_FDCWD) execv(path, argv);
		else syscall(SYS_execveat, d, path, argv, environ, 0);
		_exit(errno);
	}
	waitpid(p, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static void started(const char *self)
{
	int d = covered(DIRF, 1);
	char b[4096], line[128];
	int in = opened(self, O_RDONLY), out = openat(d, "prog", O_CREAT | O_WRONLY, 0755);
	for (ssize_t n; (n = read(in, b, sizeof b)) > 0; ) MUST(write(out, b, (size_t)n) == n);
	close(in);
	close(out);
	snprintf(line, sizeof line, "#!%s as-interpreter\n", self);
	put(d, "script", line);
	put(d, "script2", "#!prog as-interpreter\n");
	MUST(!fchmodat(d, "script", 0755, 0) && !fchmodat(d, "script2", 0755, 0));
	char *const as[] = { "prog", "as-name", "./file", NULL };
	int r;
	T((r = runs(AT_FDCWD, "./prog", as)) == 42, "./prog: %d", r);
	T((r = runs(AT_FDCWD, "prog", as)) == 42, "prog: %d", r);
	T((r = runs(AT_FDCWD, "sub/../prog", as)) == 42, "sub/../prog: %d", r);
	T((r = runs(d, "prog", as)) == 42, "execveat: %d", r);
	T((r = runs(AT_FDCWD, "./script", as)) == 42, "./script: %d", r);
	T((r = runs(AT_FDCWD, "script2", as)) == 42, "a script with a relative interpreter: %d", r);
	if (access("/dev/fd", F_OK)) return;
	T((r = runs(d, "script", as)) == 42, "execveat of a script: %d", r);
	MUST(!fcntl(d, F_SETFD, FD_CLOEXEC));
	T((r = runs(d, "script", as)) == ENOENT, "execveat of a script from a close-on-exec one: %d", r);
}

static void mounted_on(void)
{
	int d = covered(DIRF, 1);
	T(!mkdir("on", 0755) && !chdir("on") && !mount("t", ".", "tmpfs", 0, NULL), "a mount on the current directory");
	struct stat a, b;
	T(!fstatat(d, "on", &a, 0) && !fstatat(AT_FDCWD, ".", &b, 0) && a.st_dev != b.st_dev, "it is not on the held one's");
	T(!umount2(".", 0) && !fstatat(d, "on", &a, 0) && a.st_dev == b.st_dev, "umount of the current directory takes it");
	T(!fchdir(d) && !mkdir(TOP "/b", 0755) && !mount(".", TOP "/b", NULL, MS_BIND, NULL) && !strcmp(get(AT_FDCWD, TOP "/b/file"), "held"),
	  "a bind of the current directory: \"%s\"", get(AT_FDCWD, TOP "/b/file"));
	T(!mount("sub", "on", NULL, MS_BIND, NULL) && !strcmp(get(d, "on/in"), "held"), "a bind in it");
	T(!umount2("on", 0) && !has(d, "on/in"), "umount of that");
	ENDS(umount2("sub", 0), EINVAL);
}

static void after_pivot(void)
{
	/* a root of its own first, as an initramfs has */
	tmpfs(TOP "/r0");
	MUST(!chdir(TOP "/r0") && !mount(".", "/", NULL, MS_MOVE, NULL) && !chroot(".") && !chdir("/"));
	tmpfs("/r");
	MUST(!mkdir("/r/old", 0755) && !mkdir("/r/dir", 0755));
	int r = opened("/r", DIRF), dir = opened("/r/dir", DIRF), was = opened("/", DIRF);
	put(r, "dir/file", "held");
	put(was, "mine", "first");
	/* a task that has its own root in the old one keeps it */
	MUST(!mkdir("/jail", 0755));
	put(was, "jail/file", "jailed");
	int go[2];
	MUST(!pipe(go));
	fflush(stdout);
	pid_t jailed = fork();
	if (!jailed) {
		char c;
		close(go[1]);
		MUST(!chroot("/jail") && !chdir("/"));
		_exit(read(go[0], &c, 1) != 1 || strcmp(get(AT_FDCWD, "/file"), "jailed") || mkdir("/new", 0755) || !has(AT_FDCWD, "new"));
	}
	MUST(!chdir("/r/dir"));
	T(!syscall(SYS_pivot_root, "/r", "/r/old"), "pivot_root");
	T(leads(AT_FDCWD, "/", r) && leads(AT_FDCWD, "/..", r), "/ is not the new root");
	T(leads(AT_FDCWD, ".", dir) && !strcmp(get(AT_FDCWD, "file"), "held"), "the current directory went elsewhere");
	T(leads(was, ".", was) && !strcmp(get(was, "mine"), "first"), "a descriptor on the old root");
	T(!umount2("/old", MNT_DETACH), "umount of the old root");
	T(!rmdir("/old") && !has(r, "old"), "rmdir of its place");
	T(!strcmp(get(was, "mine"), "first") && !mkdirat(was, "made", 0755) && has(was, "made"), "a descriptor on the old root, unmounted");
	close(was);
	int st = 1;
	T(write(go[1], "x", 1) == 1 && waitpid(jailed, &st, 0) == jailed && !st, "a task with its root in the old one: %x", st);
	ENDS(umount2("/dir", 0), EINVAL);
	tmpfs("/n");
	put(AT_FDCWD, "/n/file", "new");
	MUST(!chdir("/n"));
	T(!syscall(SYS_pivot_root, ".", "."), "pivot_root(., .)");
	T(!umount2(".", MNT_DETACH), "umount of what lies on top");
	T(!strcmp(get(AT_FDCWD, "/file"), "new") && !strcmp(get(AT_FDCWD, "file"), "new"), "the new root");
	T(!strcmp(get(r, "dir/file"), "held") && !mkdirat(r, "made", 0755) && has(r, "made") && access("/made", F_OK), "the old one, held");
}

static void sockets(void)
{
	int d = covered(DIRF, 1);
	struct sockaddr_un a = { .sun_family = AF_UNIX, .sun_path = "gram" };
	int s = socket(AF_UNIX, SOCK_DGRAM, 0), c = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);
	char b[8];
	T(!bind(s, (struct sockaddr *)&a, sizeof a) && has(d, "gram"), "bind");
	T(!connect(c, (struct sockaddr *)&a, sizeof a) && send(c, "1", 1, 0) == 1 && recv(s, b, 8, MSG_DONTWAIT) == 1, "connect and send");
	T(!chdir("/") && send(c, "2", 1, 0) == 1 && recv(s, b, 8, MSG_DONTWAIT) == 1 && b[0] == '2', "send from another directory");
	ENDS(sendto(c, "3", 1, 0, (struct sockaddr *)&a, sizeof a), ENOENT);
	T(!fchdir(d) && sendto(c, "4", 1, 0, (struct sockaddr *)&a, sizeof a) == 1, "sendto by its name");
}

static void own_table(void)
{
	int d = covered(DIRF, 1);
	MUST(!unshare(CLONE_NEWNS));
	T(!strcmp(get(d, "file"), "held") && !strcmp(get(AT_FDCWD, "file"), "held"), "after unshare");
	T(!mount("t", "sub", "tmpfs", 0, NULL) && !has(AT_FDCWD, "sub/in"), "a mount in it, in the new table");
	T(!umount2("sub", 0) && has(AT_FDCWD, "sub/in"), "umount of it");
	fflush(stdout);
	pid_t p = (pid_t)syscall(SYS_clone, CLONE_NEWNS | SIGCHLD, 0, 0, 0, 0);
	if (!p) {
		T(!mount("t", "sub", "tmpfs", 0, NULL) && !has(AT_FDCWD, "sub/in"), "a mount in it, in a clone's table");
		fflush(stdout);
		_exit(fails != 0);
	}
	int st = 1;
	waitpid(p, &st, 0);
	T(!st && has(AT_FDCWD, "sub/in"), "the clone's mount is here");
}

int main(int argc, char **argv)
{
	static const struct { const char *name; void (*fn)(void); } cases[] = {
		{ "removed", removed }, { "..", dotdot }, { "O_PATH", opath }, { "/proc", by_proc }, { "chroot", rooted },
		{ "chroot, unmounted", rooted_lazily },
		{ "links and renames", dangling }, { "generated", generated }, { "overlay", overlay }, { "exec", NULL },
		{ "mounts", mounted_on }, { "pivot_root", after_pivot }, { "sockets", sockets }, { "unshare", own_table },
	};
	enum { N = sizeof cases / sizeof cases[0] };
	if (argc > 2 && !strcmp(argv[1], "as-interpreter")) return interpreter(argv[2]);
	if (argc > 2 && !strcmp(argv[1], "as-name")) return !strcmp(get(AT_FDCWD, argv[2]), "held") ? 42 : 43;
	int only = argc > 2 ? atoi(argv[2]) : -1, bad = 0;
	char self[256] = "";
	if (readlink("/proc/self/exe", self, sizeof self - 1) < 0) strcpy(self, argv[0]);
	setvbuf(stdout, NULL, _IOLBF, 0);
	mkdir(TOP, 0755);
	for (int i = 0; i < N; i++) {
		if (only >= 0 && only != i) continue;
		what = cases[i].name;
		pid_t p = fork();
		if (!p) {
			MUST(!unshare(CLONE_NEWNS) && !mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL));
			tmpfs(TOP);
			if (cases[i].fn) cases[i].fn();
			else started(self);
			fflush(stdout);
			_exit(fails != 0);
		}
		int st = 1;
		waitpid(p, &st, 0);
		if (st) { bad++; printf("FAIL %s: status %x\n", what, st); }
	}
	rmdir(TOP);
	printf(bad ? "FAIL test_heldways: %d of %d\n" : "OK test_heldways\n", bad, N);
	return bad != 0;
}
