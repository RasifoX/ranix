/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ".." and the name of a directory where one tree is seen in several places: from a
 * bind it is the way one came in, whatever other mount shows the same tree, and it ends
 * at the root. The answers are Linux's. Each case walks up from a place by the cwd, by a
 * descriptor and by a path, and says where it came to at every step. */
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
#include <unistd.h>
#include "asess_test.h"

#define STEPS 6
static int bad, said;
static const char W[] = "/tmp/bindway";
static struct { dev_t d; ino_t i; char n[24]; } known[48];
static int nknown;

static void need(const char *what, int r)
{
	if (!r) return;
	printf("FAIL: %s: %s\n", what, strerror(errno));
	bad = 1;
}

static const char *in(const char *rest)
{
	static char s[8][300];
	static int i;
	i = (i + 1) % 8;
	snprintf(s[i], sizeof s[i], "%s%s", W, rest);
	return s[i];
}

/* the directory at path is called name from here on */
static void note(const char *path, const char *name)
{
	struct stat st;
	if (stat(path, &st)) { need(path, -1); return; }
	known[nknown].d = st.st_dev;
	known[nknown].i = st.st_ino;
	snprintf(known[nknown++].n, sizeof known[0].n, "%s", name);
}

static const char *name_of(int at, const char *path)
{
	struct stat st;
	if (fstatat(at, path, &st, 0)) return strerror(errno);
	for (int i = nknown - 1; i >= 0; i--)
		if (known[i].d == st.st_dev && known[i].i == st.st_ino) return known[i].n;
	return "elsewhere";
}

static void make(const char *rest) { need(rest, mkdir(in(rest), 0755) && errno != EEXIST); note(in(rest), rest + 1); }
static void bind_on(const char *from, const char *to) { need(to, mount(in(from), in(to), NULL, MS_BIND | MS_REC, NULL)); }

/* got: the names met; want: those Linux gives, or others that are allowed too, after '|' */
static void compare(const char *what, const char *how, const char *got, const char *want)
{
	size_t n = strlen(got);
	for (const char *w = want; w; w = strchr(w, '|'), w = w ? w + 1 : NULL)
		if (!strncmp(w, got, n) && (!w[n] || w[n] == '|')) { said++; return; }
	printf("FAIL: %s, by %s: %s, not %s\n", what, how, got, want);
	bad = 1;
}

/* from the cwd and from fd, the same directory: the way up in STEPS steps */
static void climb(const char *what, int fd, const char *want)
{
	char a[300] = "", b[300] = "", c[300] = "", path[80];
	int at = openat(fd, ".", O_PATH | O_DIRECTORY);
	int n = snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
	int proc = !access("/proc/self/fd", F_OK);
	for (int i = 0; i < STEPS; i++) {
		snprintf(a + strlen(a), sizeof a - strlen(a), "%s%s", i ? " " : "", name_of(AT_FDCWD, "."));
		snprintf(b + strlen(b), sizeof b - strlen(b), "%s%s", i ? " " : "", name_of(at, "."));
		if (proc) snprintf(c + strlen(c), sizeof c - strlen(c), "%s%s", i ? " " : "", name_of(AT_FDCWD, path));
		if (chdir("..")) need("chdir ..", -1);
		int up = openat(at, "..", O_PATH | O_DIRECTORY);
		need("openat ..", up < 0);
		close(at);
		at = up;
		n += snprintf(path + n, sizeof path - (size_t)n, "/..");
	}
	close(at);
	compare(what, "cwd", a, want);
	compare(what, "descriptor", b, want);
	if (proc) compare(what, "path", c, want);
}

/* In a child: stand in start (outside the root to be), make root the root, then climb. With
 * call: go to the place from inside instead, and see what it is called there. */
static void from(const char *what, const char *start, const char *root, const char *call, const char *want)
{
	int s;
	char cwd[300] = "";
	fflush(stdout);
	pid_t p = fork();
	if (!p) {
		said = 0;
		int fd = open(start ? start : root, O_PATH | O_DIRECTORY);
		need(start ? start : root, fd < 0 || fchdir(fd));
		need("chroot", chroot(root));
		if (call) {
			need(call, chdir(call));
			close(fd);
			fd = open(".", O_PATH | O_DIRECTORY);
			if (!getcwd(cwd, sizeof cwd)) snprintf(cwd, sizeof cwd, "%s", strerror(errno));
			compare(what, "name", cwd, call);
		} else {
			need("fchdir", fchdir(fd));
		}
		climb(what, fd, want);
		fflush(stdout);
		_exit(bad ? 1 : 0);
	}
	waitpid(p, &s, 0);
	if (s) bad = 1;
	else said++;
}

/* the root changes once more, to where the cwd is ("." or a directory above) */
static void nested(const char *what, const char *root, const char *place, const char *second, const char *want)
{
	int s;
	fflush(stdout);
	pid_t p = fork();
	if (!p) {
		need(root, chroot(root) || chdir("/") || chdir(place));
		int fd = open(".", O_PATH | O_DIRECTORY);
		need("second chroot", chroot(second));
		climb(what, fd, want);
		fflush(stdout);
		_exit(bad ? 1 : 0);
	}
	waitpid(p, &s, 0);
	if (s) bad = 1;
	else said++;
}

/* the initramfs itself is no root pivot_root can put away: one that is */
static void own_root(void)
{
	need("unshare", unshare(CLONE_NEWNS));
	mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
	need("tmpfs", mount("own", W, "tmpfs", 0, NULL) || chdir(W) || mkdir("proc", 0755));
	need("directories", mkdir("tmp", 0755) || mkdir(W + 1, 0755));
	need("proc", mount("/proc", "proc", NULL, MS_BIND | MS_REC, NULL));
	need("move the root", mount(".", "/", NULL, MS_MOVE, NULL) || chroot(".") || chdir("/"));
}

static void scene(void)
{
	need("tmpfs", mount("bindway", W, "tmpfs", 0, NULL));
	note("/", "/");
	note("/tmp", "tmp");
	note(W, "W");
	make("/out"); make("/other"); make("/two"); make("/a");
	make("/jail"); make("/jail/s"); make("/jail/s/x"); make("/jail/s/x/y"); make("/jail/in"); make("/jail/in/b"); make("/jail/m"); make("/jail/proc");
	need("bind /proc", mount("/proc", in("/jail/proc"), NULL, MS_BIND | MS_REC, NULL));
}

static void subtree(void)      /* the jail bound in a bind of one of its own directories */
{
	bind_on("/jail/s", "/out");
	need("bind", mount(in("/jail"), in("/out/x"), NULL, MS_BIND, NULL));
	char x[300], y[300];
	snprintf(x, sizeof x, "%s", in("/out/x"));
	snprintf(y, sizeof y, "%s", in("/out/x/in"));
	from("bind in a bound subtree", x, x, NULL, "jail jail jail jail jail jail");
	from("bind in a bound subtree, one deeper", y, x, NULL, "jail/in jail jail jail jail jail");
	from("bind in a bound subtree, from inside", NULL, x, "/s/x", "jail/s/x jail/s jail jail jail jail");
	from("the subtree itself", in("/out/x"), in("/out"), NULL, "jail jail/s jail/s jail/s jail/s jail/s|jail jail jail jail jail jail");
}

static void source(void)       /* a directory that is bound elsewhere, by its own name */
{
	char b[300];
	int s, fd = open(in("/jail/s"), O_PATH | O_DIRECTORY);
	make("/other/n"); make("/other/m");
	bind_on("/jail/s", "/other/n");
	need("fchdir", fchdir(fd));
	compare("opened before it was bound", "name", getcwd(b, sizeof b) ? b : strerror(errno), in("/jail/s"));
	climb("opened before it was bound", fd, "jail/s jail W tmp / /");
	close(fd);
	fd = open(in("/jail/s"), O_PATH | O_DIRECTORY);
	need("fchdir", fchdir(fd));
	compare("bound elsewhere", "name", getcwd(b, sizeof b) ? b : strerror(errno), in("/jail/s"));
	climb("bound elsewhere", fd, "jail/s jail W tmp / /");
	from("bound outside", NULL, in("/jail"), "/s", "jail/s jail jail jail jail jail");
	from("bound outside, below it", NULL, in("/jail"), "/s/x/y", "jail/s/x/y jail/s/x jail/s jail jail jail");
	from("bound outside, held", in("/jail/s/x"), in("/jail"), NULL, "jail/s/x jail/s jail jail jail jail");
	/* known difference: in a chroot ".." from a directory held outside it stays there */
	from("held in the bind", in("/other/n/x"), in("/jail"), NULL, "jail/s/x jail/s other W tmp /|jail/s/x jail/s/x jail/s/x jail/s/x jail/s/x jail/s/x");
	nested("bound outside, a root in it", in("/jail"), "/s/x", "/s", "jail/s/x jail/s jail/s jail/s jail/s jail/s");
	need("read-only bind", mount(NULL, in("/other/n"), NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL));
	fflush(stdout);
	pid_t p = fork();
	if (!p) {
		need("chroot", chroot(in("/jail")) || chdir("/"));
		need("a file beside the read-only bind", open("/s/new", O_CREAT | O_WRONLY, 0600) < 0);
		fflush(stdout);
		_exit(bad ? 1 : 0);
	}
	waitpid(p, &s, 0);
	if (s) bad = 1;
	need("no file in the read-only bind", open(in("/other/n/new2"), O_CREAT | O_WRONLY, 0600) >= 0);
	bind_on("/jail", "/other/m");
	from("the root bound outside too", NULL, in("/jail"), "/s", "jail/s jail jail jail jail jail");
}

static void covered(void)      /* what is mounted where the root's directory is bound elsewhere, and on it itself */
{
	make("/other/m");
	bind_on("/jail", "/other/m");
	bind_on("/two", "/other/m/s");
	bind_on("/other", "/other/m");
	from("covered elsewhere", NULL, in("/jail"), "/", "jail jail jail jail jail jail");
	from("covered elsewhere, one deeper", NULL, in("/jail"), "/s", "jail/s jail jail jail jail jail");
	need("bind", mount(in("/jail"), in("/a"), NULL, MS_BIND, NULL));
	bind_on("/two", "/a/in");
	bind_on("/other", "/jail");
	from("covered in its own place", NULL, in("/a"), "/", "jail jail jail jail jail jail");
	from("covered in its own place, one deeper", NULL, in("/a"), "/s", "jail/s jail jail jail jail jail");
	from("covered in its own place, on a mount of the root's", NULL, in("/a"), "/in", "two jail jail jail jail jail");
}

static void unmounted(void)    /* the same with a root that lies in no mount but the first */
{
	need("directories", mkdir("/bindway-j", 0755) || mkdir("/bindway-j/s", 0755) || mkdir("/bindway-o", 0755));
	note("/bindway-j", "j");
	note("/bindway-j/s", "j/s");
	need("binds", mount("/bindway-j", "/bindway-o", NULL, MS_BIND, NULL) || mount("/", "/bindway-o/s", NULL, MS_BIND, NULL) ||
	              mount("/", "/bindway-o", NULL, MS_BIND, NULL));
	from("in no mount", NULL, "/bindway-j", "/", "j j j j j j");
	from("in no mount, one deeper", NULL, "/bindway-j", "/s", "j/s j j j j j");
}

static void twice(void)        /* the whole tree in two places, the jail below itself */
{
	bind_on("/jail", "/jail/in/b");
	need("tree again", mount(W, in("/two"), NULL, MS_BIND | MS_REC, NULL));
	from("below itself", NULL, in("/jail"), "/in/b", "jail jail/in jail jail jail jail");
	from("below itself, held", in("/jail/in/b/s"), in("/jail"), NULL, "jail/s jail jail/in jail jail jail");
	from("tree in a second place", in("/two/jail/in"), in("/two/jail"), NULL, "jail/in jail jail jail jail jail");
	from("tree in a second place, below itself", NULL, in("/two/jail"), "/in/b", "jail jail/in jail jail jail jail");
	from("tree in a second place, below itself, held", in("/two/jail/in/b/s/x"), in("/two/jail"), NULL, "jail/s/x jail/s jail jail/in jail jail");
	nested("a root inside the root", in("/jail"), "/in/b", ".", "jail jail jail jail jail jail");
	nested("a root inside the root, one deeper", in("/jail"), "/in/b/s", "..", "jail/s jail jail jail jail jail");
}

static void other_mount(void)  /* a filesystem inside the jail, the jail bound in it */
{
	need("inner tmpfs", mount("inner", in("/jail/m"), "tmpfs", 0, NULL));
	note(in("/jail/m"), "m");
	make("/jail/m/r"); make("/jail/m/new");
	bind_on("/jail", "/jail/m/r");
	from("on a mount inside", NULL, in("/jail"), "/m/r", "jail m jail jail jail jail");
	from("on a mount inside, held", in("/jail/m/r/s"), in("/jail"), NULL, "jail/s jail m jail jail jail");
	nested("a root on a mount inside", in("/jail"), "/m/r", ".", "jail jail jail jail jail jail");
	nested("a root on a mount inside, one deeper", in("/jail"), "/m/r/s", "/m/r", "jail/s jail jail jail jail jail");
}

static void moved(void)        /* the mount the root is on goes elsewhere, and away */
{
	need("tmpfs", mount("inner", in("/out"), "tmpfs", 0, NULL));
	make("/out/new");
	need("bind", mount(in("/jail"), in("/a"), NULL, MS_BIND, NULL));
	int w = open(W, O_PATH | O_DIRECTORY), fd = open(in("/a/s"), O_PATH | O_DIRECTORY);
	need("chroot", chroot(in("/a")) || fchdir(w));
	need("move", mount("a", "out/new", NULL, MS_MOVE, NULL) || fchdir(fd));
	climb("the root's mount was moved", fd, "jail/s jail jail jail jail jail");
	need("fchdir", fchdir(w));
	int kept = umount2("out/new", MNT_DETACH);
	need("lazy umount", kept && errno != EBUSY);   /* a root's mount may be refused */
	need("fchdir", fchdir(fd));
	climb(kept ? "the root's mount stayed" : "the root's mount was taken away", fd, "jail/s jail jail jail jail jail");
}

static void own_table(void)    /* the same with a mount table of its own */
{
	bind_on("/jail", "/jail/in/b");
	need("chroot", chroot(in("/jail")) || chdir("/in/b/s"));
	need("unshare", unshare(CLONE_NEWNS));
	int fd = open(".", O_PATH | O_DIRECTORY);
	climb("another mount table", fd, "jail/s jail jail/in jail jail jail");
	need("chdir", chdir("/in/b") || chroot("."));
	close(fd);
	fd = open("s", O_PATH | O_DIRECTORY);
	need("fchdir", fchdir(fd));
	climb("another mount table, a root inside the root", fd, "jail/s jail jail jail jail jail");
}

static void pivoted(void)      /* the old root of a pivot_root, and a place held in it */
{
	make("/new");
	need("new root", mount("new", in("/new"), "tmpfs", 0, NULL));
	note(in("/new"), "new");
	make("/new/old"); make("/new/b"); make("/new/proc");
	bind_on("/jail", "/new/b");
	need("bind /proc", mount("/proc", in("/new/proc"), NULL, MS_BIND | MS_REC, NULL));
	int held = open(in("/jail/s"), O_PATH | O_DIRECTORY), b = open(in("/new/b/s"), O_PATH | O_DIRECTORY);
	need("chdir", chdir(in("/new")));
	need("pivot_root", (int)syscall(SYS_pivot_root, ".", "old"));
	int fd = open(".", O_PATH | O_DIRECTORY);
	climb("the new root", fd, "new new new new new new");
	need("fchdir", fchdir(b));
	climb("a bind in the new root", b, "jail/s jail new new new new");
	need("detach the old root", umount2("/old", MNT_DETACH));
	need("fchdir", fchdir(held) || chroot(".."));
	climb("a root in the old root", held, "jail/s jail jail jail jail jail");
	need("fchdir", fchdir(b) || chroot(".."));
	climb("a root in the new root", b, "jail/s jail jail jail jail jail");
}

static void overlaid(void)     /* an overlay as the root, bound below itself */
{
	char o[700];
	make("/low"); make("/low/d"); make("/low/d/e"); make("/up"); make("/work"); make("/ov");
	snprintf(o, sizeof o, "lowerdir=%s,upperdir=%s,workdir=%s", in("/low"), in("/up"), in("/work"));
	if (mount("o", in("/ov"), "overlay", 0, o)) { printf("skip: overlay: %s\n", strerror(errno)); said++; return; }
	note(in("/ov"), "ov"); note(in("/ov/d"), "ov/d");
	bind_on("/ov", "/ov/d/e");
	from("overlay below itself", NULL, in("/ov"), "/d/e", "ov ov/d ov ov ov ov");
	from("overlay below itself, held", in("/ov/d/e/d"), in("/ov"), NULL, "ov/d ov ov/d ov ov ov");
	nested("a root inside an overlay's root", in("/ov"), "/d/e", ".", "ov ov ov ov ov ov");
}

static void in_session(void)   /* a session with that root, which has a mount table of its own */
{
	static const char *const roots[] = { "/jail", "/two/jail", "/out/x" };
	int keep[] = { 1 }, pfd[2], out = dup(1);
	char line[400];
	bind_on("/jail", "/jail/in/b");
	need("tree again", mount(W, in("/two"), NULL, MS_BIND | MS_REC, NULL));
	bind_on("/jail/s", "/out");
	need("bind", mount(in("/jail"), in("/out/x"), NULL, MS_BIND, NULL));
	for (int i = 0; i < 3; i++) {
		fflush(stdout);
		need("pipe", pipe(pfd));
		dup2(pfd[1], 1);   /* a session keeps no file, only a pipe */
		close(pfd[1]);
		long sfd = sess_create(in(roots[i]), UID, keep, 1, 0);
		if (sfd < 0 && errno == ENOSYS) { dup2(out, 1); printf("skip: no sessions here\n"); said++; return; }
		long pid = sess_spawn(sfd);
		if (!pid) {
			int fd = open("/", O_PATH | O_DIRECTORY);
			need("fchdir", fchdir(fd));
			climb("a session's root", fd, "jail jail jail jail jail jail");
			fd = open("/s/x", O_PATH | O_DIRECTORY);
			need("fchdir", fchdir(fd));
			climb("in a session", fd, "jail/s/x jail/s jail jail jail jail");
			compare("a session's /proc/self/root", "path", name_of(AT_FDCWD, "/proc/self/root/.."), "jail");
			fflush(stdout);
			_exit(bad);
		}
		dup2(out, 1);
		need("session", pid < 0);
		for (ssize_t n; (n = read(pfd[0], line, sizeof line)) > 0;) fwrite(line, 1, (size_t)n, stdout);
		if (pid > 0) sess_reap((pid_t)pid);
		close(pfd[0]);
		close((int)sfd);
		bad |= fails != 0;
		said++;
	}
}

static void seen(void)         /* the root and the cwd of a task, by /proc */
{
	bind_on("/jail", "/jail/in/b");
	need("chroot", chroot(in("/jail")) || chdir("/in/b"));
	compare("/proc/self/root", "path", name_of(AT_FDCWD, "/proc/self/root/.."), "jail");
	compare("/proc/self/root/in/b", "path", name_of(AT_FDCWD, "/proc/self/root/in/b/.."), "jail/in");
	compare("/proc/self/root/in/b/../..", "path", name_of(AT_FDCWD, "/proc/self/root/in/b/../../.."), "jail");
	compare("/proc/self/cwd", "path", name_of(AT_FDCWD, "/proc/self/cwd/.."), "jail/in");
	compare("/proc/self/cwd/../..", "path", name_of(AT_FDCWD, "/proc/self/cwd/../../.."), "jail");
}

/* A switch of the root as systemd makes it: /run is bound into the new root and its first
 * mount stays behind. A view of "/" is built below /run, and mounts made by descriptors. */
static void view(const char *what, const char *stage)
{
	char p[300], up[300], self[64], cwd[300] = "";
	mkdir(stage, 0755);
	need("bind of /", mount("/", stage, NULL, MS_BIND | MS_REC, NULL));
	snprintf(p, sizeof p, "%s/run/cred", stage);
	snprintf(up, sizeof up, "%s", stage);
	*strrchr(up, '/') = 0;
	need("chdir", chdir(stage) || chdir(".."));
	compare(what, "..", getcwd(cwd, sizeof cwd) ? cwd : strerror(errno), up[0] ? up : "/");
	int fd = open(p, O_PATH | O_DIRECTORY | O_NOFOLLOW), n = 0, other = 0;
	need(p, fd < 0);
	snprintf(self, sizeof self, "/proc/self/fd/%d", fd);
	need("bind by the descriptor", mount("/run/none", self, NULL, MS_BIND | MS_REC, NULL));
	char l[4096], t[1024];
	FILE *f = fopen("/proc/self/mountinfo", "r");
	while (f && fgets(l, sizeof l, f)) {
		if (sscanf(l, "%*d %*d %*s %*s %1023s", t) != 1) continue;
		n += !strcmp(t, p);
		other += !strcmp(t, "/run/cred");
	}
	if (f) fclose(f);
	if (n == 1 && !other) { said++; return; }
	printf("FAIL: %s: the mount is listed %d times at %s and %d times at /run/cred\n", what, n, p, other);
	bad = 1;
}

static void switched(void)
{
	need("dirs", mkdir("/run", 0755) || mkdir("/sr", 0755));
	need("run", mount("run", "/run", "tmpfs", 0, NULL) || mkdir("/run/cred", 0755) || mkdir("/run/none", 0755) || mkdir("/run/sd", 0755));
	need("new root", mount("sr", "/sr", "tmpfs", 0, NULL) || mkdir("/sr/run", 0755) || mkdir("/sr/proc", 0755));
	need("binds", mount("/proc", "/sr/proc", NULL, MS_BIND | MS_REC, NULL) || mount("/run", "/sr/run", NULL, MS_BIND | MS_REC, NULL));
	need("chdir", chdir("/sr"));
	need("pivot_root", (int)syscall(SYS_pivot_root, ".", "."));
	need("detach", umount2(".", MNT_DETACH) || chdir("/"));
	fflush(stdout);
	int s;
	pid_t p = fork();
	if (!p) { need("unshare", unshare(CLONE_NEWNS)); view("a view below /run", "/run/sd/root"); fflush(stdout); _exit(bad); }
	waitpid(p, &s, 0);
	if (s) bad = 1;
	view("a view beside /run", "/stage");
}

static void run(void (*f)(void))
{
	int s;
	fflush(stdout);
	pid_t p = fork();
	if (!p) {
		bad = said = 0;
		if (f == unmounted) {
			need("unshare", unshare(CLONE_NEWNS));
			mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
		} else {
			own_root();
			scene();
		}
		if (!bad) f();
		fflush(stdout);
		_exit(bad || !said);
	}
	waitpid(p, &s, 0);
	if (s) bad = 1;
}

int main(void)
{
	mkdir(W, 0755);
	run(subtree);
	run(source);
	run(covered);
	run(unmounted);
	rmdir("/bindway-j/s"); rmdir("/bindway-j"); rmdir("/bindway-o");
	run(twice);
	run(other_mount);
	run(moved);
	run(own_table);
	run(pivoted);
	run(overlaid);
	run(in_session);
	run(seen);
	run(switched);
	rmdir(W);
	puts(bad ? "bindway FAIL" : "bindway OK");
	return bad;
}
