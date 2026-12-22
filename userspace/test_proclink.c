/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /proc/PID/fd/N and /proc/PID/exe lead to the open file itself, whatever its name
 * leads to by then (Linux's nd_jump_link).
 *	over	another file renamed over the name: open, stat, chmod, truncate and utimes
 *		of the link reach the first file, and leave the second alone
 *	away	the file renamed, then unlinked, with another made under its old name
 *	dir	a directory moved away, another made in its place: names below the link
 *	hidden	a mount over the file's directory, and a chroot with a file of the same
 *		name in it
 *	search	a file below a directory the caller may not search: its own mode counts
 *	flags	what open says of the link: O_NOFOLLOW, O_CREAT, O_EXCL, O_PATH
 *	exe	a running program whose name leads to another program now
 * Prints FAIL lines, then OK or FAIL. Stages that need root say so and are skipped. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
static const char *stage;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s: ", stage); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

static char dir[] = "/tmp/proclink.XXXXXX";
static char names[8][160];

/* dir/a, in one of a few buffers taken in turn */
static const char *at(const char *a)
{
	static int i;
	char *b = names[i++ % 8];
	snprintf(b, sizeof names[0], "%s/%s", dir, a);
	return b;
}

static int make(const char *path, const char *text)
{
	int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0644);
	if (fd < 0 || write(fd, text, strlen(text)) != (ssize_t)strlen(text)) { CHECK(0, "%s not made: %s", path, strerror(errno)); return -1; }
	return fd;
}

static const char *linkof(int fd, const char *below)
{
	static char b[2][64];
	static int i;
	char *l = b[i++ % 2];
	snprintf(l, sizeof b[0], "/proc/self/fd/%d%s", fd, below);
	return l;
}

/* what path holds, or the errno of its open */
static const char *text(const char *path, int flags)
{
	static char b[64];
	int fd = open(path, flags);
	if (fd < 0) { snprintf(b, sizeof b, "[%s]", strerror(errno)); return b; }
	ssize_t n = read(fd, b, sizeof b - 1);
	b[n > 0 ? n : 0] = 0;
	close(fd);
	return b;
}

static ino_t ino(const char *path)
{
	struct stat st;
	return stat(path, &st) ? 0 : st.st_ino;
}

static struct stat fst(int fd)
{
	struct stat st = { 0 };
	fstat(fd, &st);
	return st;
}

/* open file fd holds "first"; its name, if any, leads to other, "second" */
static void leads_to_first(int fd, int other)
{
	const char *t;
	t = text(linkof(fd, ""), O_RDONLY);
	CHECK(!strcmp(t, "first"), "open of the link reads \"%s\"", t);
	CHECK(ino(linkof(fd, "")) == fst(fd).st_ino, "stat of the link gives inode %lu, the file is %lu, the other %lu",
	      (unsigned long)ino(linkof(fd, "")), (unsigned long)fst(fd).st_ino, (unsigned long)fst(other).st_ino);
	CHECK(!chmod(linkof(fd, ""), 0640) && (fst(fd).st_mode & 07777) == 0640, "chmod of the link: %s, the file has %o",
	      strerror(errno), fst(fd).st_mode & 07777);
	CHECK((fst(other).st_mode & 07777) == 0644, "chmod of the link gave the other file %o", fst(other).st_mode & 07777);
	struct timespec tv[2] = { { 1000, 0 }, { 1000, 0 } };
	CHECK(!utimensat(AT_FDCWD, linkof(fd, ""), tv, 0) && fst(fd).st_mtime == 1000, "utimensat of the link: %s", strerror(errno));
	CHECK(fst(other).st_mtime != 1000, "utimensat of the link reached the other file");
	CHECK(!access(linkof(fd, ""), R_OK), "access of the link: %s", strerror(errno));
	CHECK(!truncate(linkof(fd, ""), 3) && fst(fd).st_size == 3, "truncate of the link: %s, the file has %ld bytes",
	      strerror(errno), (long)fst(fd).st_size);
	CHECK(fst(other).st_size == 6, "truncate of the link left the other file %ld bytes", (long)fst(other).st_size);
	int w = open(linkof(fd, ""), O_WRONLY | O_TRUNC);
	CHECK(w >= 0 && fst(fd).st_size == 0, "open with O_TRUNC: %s, the file has %ld bytes", strerror(errno), (long)fst(fd).st_size);
	CHECK(fst(other).st_size == 6, "open with O_TRUNC left the other file %ld bytes", (long)fst(other).st_size);
	if (w >= 0) { CHECK(write(w, "first", 5) == 5 && fst(fd).st_size == 5, "a write through it"); close(w); }
}

static void over(void)
{
	stage = "over";
	int a = make(at("a"), "first"), b = make(at("b"), "second");
	if (rename(at("b"), at("a"))) { CHECK(0, "rename: %s", strerror(errno)); return; }
	leads_to_first(a, b);
	close(a); close(b); unlink(at("a"));
}

static void away(void)
{
	stage = "away";
	int a = make(at("a"), "first");
	if (rename(at("a"), at("moved"))) { CHECK(0, "rename: %s", strerror(errno)); return; }
	CHECK(!strcmp(text(linkof(a, ""), O_RDONLY), "first"), "no file under the old name: the link reads \"%s\"", text(linkof(a, ""), O_RDONLY));
	int b = make(at("a"), "second");
	leads_to_first(a, b);
	/* it has a name still: linkat gives it one more */
	CHECK(!linkat(AT_FDCWD, linkof(a, ""), AT_FDCWD, at("again"), AT_SYMLINK_FOLLOW) && ino(at("again")) == fst(a).st_ino,
	      "linkat of the link: %s", strerror(errno));
	stage = "away, unlinked";
	unlink(at("moved")); unlink(at("again"));
	leads_to_first(a, b);
	CHECK(linkat(AT_FDCWD, linkof(a, ""), AT_FDCWD, at("again"), AT_SYMLINK_FOLLOW) == -1 && errno == ENOENT,
	      "linkat of a file without a name: %s", strerror(errno));
	close(a); close(b); unlink(at("a")); unlink(at("again"));
}

static void moved_dir(void)
{
	stage = "dir";
	char in_d[180];
	mkdir(at("d"), 0755);
	snprintf(in_d, sizeof in_d, "%s/x", at("d"));
	close(make(in_d, "first"));
	int d = open(at("d"), O_RDONLY | O_DIRECTORY);
	rename(at("d"), at("e"));
	const char *t = text(linkof(d, "/x"), O_RDONLY);
	CHECK(!strcmp(t, "first"), "moved: the name below the link reads \"%s\"", t);
	mkdir(at("d"), 0755);
	close(make(in_d, "second"));
	t = text(linkof(d, "/x"), O_RDONLY);
	CHECK(!strcmp(t, "first"), "another in its place: the name below the link reads \"%s\"", t);
	CHECK(ino(linkof(d, "")) == fst(d).st_ino, "stat of the link gives another directory");
	CHECK(ino(linkof(d, "/..")) == ino(dir), "..: not the directory above");
	int n = open(linkof(d, "/new"), O_CREAT | O_WRONLY, 0644);
	CHECK(n >= 0 && !access(at("e/new"), F_OK), "a file made below the link: %s", strerror(errno));
	if (n >= 0) close(n);
	unlink(at("e/new")); unlink(at("e/x")); rmdir(at("e")); unlink(in_d); rmdir(at("d"));
	/* removed: the directory is there while it is open, and takes no names */
	CHECK(ino(linkof(d, "")) == fst(d).st_ino, "removed: stat of the link: %s", strerror(errno));
	CHECK(open(linkof(d, "/x"), O_CREAT | O_WRONLY, 0644) == -1 && errno == ENOENT, "removed: a file made below it: %s", strerror(errno));
	close(d);
}

/* in a child: 0 when it could be tried */
static int child(int (*f)(void))
{
	fflush(stdout);
	pid_t c = fork();
	if (c == 0) { fails = 0; int r = f(); fflush(stdout); _exit(r ? 77 : fails ? 1 : 0); }
	int st = 0;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || (WEXITSTATUS(st) && WEXITSTATUS(st) != 77)) fails++;
	return WIFEXITED(st) && WEXITSTATUS(st) == 77;
}

static int hidden_in(void)
{
	if (unshare(CLONE_NEWNS) || mount("none", "/", NULL, MS_REC | MS_PRIVATE, NULL)) return 1;
	mkdir(at("m"), 0755);
	int a = make(at("m/a"), "first");
	if (mount("none", at("m"), "tmpfs", 0, NULL)) return 1;
	int b = make(at("m/a"), "second");
	stage = "hidden by a mount";
	leads_to_first(a, b);
	close(b);
	CHECK(!umount(at("m")), "umount: %s", strerror(errno));

	/* a root of its own, with a file of the same path in it */
	stage = "hidden by a chroot";
	char p[400], *root = strdup(at("root"));
	mkdir(root, 0755);
	snprintf(p, sizeof p, "%s/proc", root); mkdir(p, 0755);
	if (mount("proc", p, "proc", 0, NULL)) return 1;
	snprintf(p, sizeof p, "%s/tmp", root); mkdir(p, 0755);
	snprintf(p, sizeof p, "%s%s", root, dir); mkdir(p, 0755);
	snprintf(p, sizeof p, "%s%s", root, at("m")); mkdir(p, 0755);
	snprintf(p, sizeof p, "%s%s", root, at("m/a"));
	b = make(p, "second");
	int d = open(at("m"), O_RDONLY | O_DIRECTORY);
	if (chroot(root) || chdir("/")) { CHECK(0, "chroot: %s", strerror(errno)); return 0; }
	leads_to_first(a, b);
	const char *t = text(linkof(d, "/a"), O_RDONLY);
	CHECK(!strcmp(t, "first"), "the name below a directory's link reads \"%s\"", t);
	return 0;
}

static int search_in(void)
{
	stage = "search";
	mkdir(at("shut"), 0700);
	int a = make(at("shut/a"), "first");
	int no = make(at("shut/no"), "closed");
	fchmod(no, 0600);
	if (setresgid(65534, 65534, 65534) || setresuid(65534, 65534, 65534)) return 1;
	const char *t = text(at("shut/a"), O_RDONLY);
	CHECK(t[0] == '[', "the name can be read: \"%s\"", t);
	t = text(linkof(a, ""), O_RDONLY);
	CHECK(!strcmp(t, "first"), "the link of a file anyone may read gives \"%s\"", t);
	CHECK(open(linkof(a, ""), O_WRONLY) == -1 && errno == EACCES, "the link opens for writing: %s", strerror(errno));
	CHECK(open(linkof(no, ""), O_RDONLY) == -1 && errno == EACCES, "the link of a file only root may read: %s", strerror(errno));
	return 0;
}

static void flags(void)
{
	stage = "flags";
	int a = make(at("a"), "first");
	unlink(at("a"));
	const char *t;
	CHECK(open(linkof(a, ""), O_RDONLY | O_NOFOLLOW) == -1 && errno == ELOOP, "O_NOFOLLOW: %s", strerror(errno));
	CHECK(open(linkof(a, ""), O_RDWR | O_CREAT | O_EXCL, 0644) == -1 && errno == EEXIST, "O_CREAT with O_EXCL: %s", strerror(errno));
	t = text(linkof(a, ""), O_RDWR | O_CREAT);
	CHECK(!strcmp(t, "first"), "O_CREAT: \"%s\"", t);
	CHECK(open(linkof(a, ""), O_RDONLY | O_DIRECTORY) == -1 && errno == ENOTDIR, "O_DIRECTORY: %s", strerror(errno));
	CHECK(open(linkof(a, "/x"), O_RDONLY) == -1 && errno == ENOTDIR, "a name below a file: %s", strerror(errno));
	mkdir(at("a"), 0755);
	close(make(at("a/x"), "inside"));
	CHECK(open(linkof(a, "/x"), O_RDONLY) == -1 && errno == ENOTDIR, "a name below a file, its name a directory now: %s", strerror(errno));
	int p = open(linkof(a, ""), O_PATH), l = open(linkof(a, ""), O_PATH | O_NOFOLLOW);
	CHECK(p >= 0 && fst(p).st_ino == fst(a).st_ino, "O_PATH: %s", strerror(errno));
	CHECK(l >= 0 && S_ISLNK(fst(l).st_mode), "O_PATH with O_NOFOLLOW is not the link");
	t = text(linkof(p, ""), O_RDONLY);
	CHECK(!strcmp(t, "first"), "through an O_PATH descriptor: \"%s\"", t);
	close(p); close(l); close(a);
	int s[2], q[2];
	if (!socketpair(AF_UNIX, SOCK_STREAM, 0, s))
		CHECK(open(linkof(s[0], ""), O_RDWR) == -1 && errno == ENXIO, "a socket: %s", strerror(errno));
	if (!pipe(q)) {
		int w = open(linkof(q[1], ""), O_WRONLY);
		char c = 0;
		CHECK(w >= 0 && write(w, "p", 1) == 1 && read(q[0], &c, 1) == 1 && c == 'p', "a pipe: %s", strerror(errno));
		CHECK(ino(linkof(q[0], "")) == fst(q[0]).st_ino, "stat of a pipe's link");
		CHECK(ino(linkof(s[0], "")) == fst(s[0]).st_ino, "stat of a socket's link");
	}
}

/* ── exe ── */
/* a copy of this program at to, with mark for its last byte */
static int program(const char *to, char mark)
{
	char b[65536];
	int in = open("/proc/self/exe", O_RDONLY), out = open(to, O_CREAT | O_TRUNC | O_WRONLY, 0755);
	ssize_t n = 0;
	while (in >= 0 && out >= 0 && (n = read(in, b, sizeof b)) > 0)
		if (write(out, b, (size_t)n) != n) return -1;
	if (in < 0 || out < 0 || n < 0 || write(out, &mark, 1) != 1) return -1;
	close(in);
	return close(out);
}

/* the last byte of path; as a program, the test says its own exe's to its parent */
static int last_byte(const char *path)
{
	char c = 0;
	int fd = open(path, O_RDONLY);
	if (fd < 0) return -errno;
	lseek(fd, -1, SEEK_END);
	int n = (int)read(fd, &c, 1);
	close(fd);
	return n == 1 ? c : -1000;
}

static int as_program(void)
{
	char c;
	while (read(0, &c, 1) == 1) {
		int m = last_byte("/proc/self/exe");
		if (write(1, &m, sizeof m) != sizeof m) return 1;
	}
	return 0;
}

static void exe(void)
{
	stage = "exe";
	int to[2], from[2];
	if (program(at("p"), 1) || program(at("q"), 2) || pipe2(to, O_CLOEXEC) || pipe2(from, O_CLOEXEC)) { CHECK(0, "no copies: %s", strerror(errno)); return; }
	ino_t first = ino(at("p"));
	pid_t c = fork();
	if (c == 0) {
		dup2(to[0], 0); dup2(from[1], 1);
		execl(at("p"), "p", "--image", (char *)NULL);
		_exit(90);
	}
	char link[64];
	snprintf(link, sizeof link, "/proc/%d/exe", (int)c);
	const char *when[] = { "as started", "another program renamed over it", "unlinked" };
	for (int i = 0; i < 3; i++) {
		if (i == 1 && rename(at("q"), at("p"))) CHECK(0, "rename: %s", strerror(errno));
		if (i == 2) unlink(at("p"));
		int own = -2000;
		if (write(to[1], "?", 1) != 1 || read(from[0], &own, sizeof own) != sizeof own) CHECK(0, "%s: no answer", when[i]);
		CHECK(own == 1, "%s: /proc/self/exe ends in %d, not 1", when[i], own);
		CHECK(last_byte(link) == 1, "%s: /proc/PID/exe ends in %d, not 1", when[i], last_byte(link));
		CHECK(ino(link) == first, "%s: stat of /proc/PID/exe gives inode %lu, not %lu", when[i], (unsigned long)ino(link), (unsigned long)first);
	}
	CHECK(open(link, O_WRONLY) == -1 && errno == ETXTBSY, "a running program opens for writing: %s", strerror(errno));
	close(to[1]);
	waitpid(c, NULL, 0);
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "--image")) return as_program();
	signal(SIGPIPE, SIG_IGN);
	if (!mkdtemp(dir)) { printf("FAIL no directory\nFAIL\n"); return 1; }
	chmod(dir, 0755);
	over();
	away();
	moved_dir();
	flags();
	exe();
	if (geteuid() || child(hidden_in)) printf("hidden: skipped, not root or no mount\n");
	if (geteuid() || child(search_in)) printf("search: skipped, not root\n");
	char cmd[64];
	snprintf(cmd, sizeof cmd, "rm -rf %s", dir);
	if (system(cmd)) printf("%s stays\n", dir);
	printf(fails ? "FAIL\n" : "OK\n");
	return fails != 0;
}
