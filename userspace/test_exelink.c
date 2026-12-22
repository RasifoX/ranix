/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /proc/PID/exe and /proc/PID/fd/N lead to the open file itself, not to a name
 * of it (Linux proc_pid_get_link): with the file removed, replaced, renamed, a
 * memfd, run through a read-only clone of its mount (open_tree, mount_setattr:
 * how crun protects itself) or opened before a chroot, stat, open, exec, chmod
 * and a walk through a directory's link still reach that file. So does any chain
 * of links that ends there: a log file that points at /dev/stdout, a pipe. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef SYS_open_tree
#define SYS_open_tree 428
#endif
#ifndef SYS_mount_setattr
#define SYS_mount_setattr 442
#endif

static int bad;
static void want(int ok, const char *what)
{
	if (ok) return;
	printf("FAIL: %s (%s)\n", what, strerror(errno));
	bad = 1;
}

static void put(const char *path, const char *text, mode_t mode)
{
	int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, mode);
	want(fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text), path);
	close(fd);
}

static int same(const struct stat *a, const struct stat *b)
{
	return a->st_ino == b->st_ino && a->st_dev == b->st_dev && a->st_size == b->st_size;
}

static void copy_self(int out)
{
	char buf[65536];
	int in = open("/proc/self/exe", O_RDONLY);
	ssize_t n;
	while ((n = read(in, buf, sizeof buf)) > 0) want(write(out, buf, (size_t)n) == n, "copy");
	close(in);
}

/* argv[1] "child": what this process's exe link says about it, on fd 3 as a
 * struct stat, twice: by stat, and by fstat of an open of it. Exit 0 with both
 * there; bit 1: the open file's mount is read-only; then wait for stdin's end. */
static int child(void)
{
	struct stat st[2];
	struct statfs sf;
	char c;
	memset(st, 0, sizeof st);
	int fd = open("/proc/self/exe", O_RDONLY);
	if (stat("/proc/self/exe", &st[0]) || fd < 0 || fstat(fd, &st[1]) || fstatfs(fd, &sf)) return 1;
	if (write(3, st, sizeof st) != sizeof st) return 1;
	close(3);
	while (read(0, &c, 1) > 0) ;
	return sf.f_flags & 1 /* ST_RDONLY */ ? 2 : 0;
}

/* Run fd (execveat with an empty path), or path; returns the exit status. In
 * out what the child's exe link said, in *other what this process sees by
 * /proc/<child>/exe. */
static int run(int fd, const char *path, struct stat out[2], struct stat *other)
{
	int say[2], hold[2], st = -1;
	want(!pipe(say) && !pipe(hold), "pipe");
	pid_t p = fork();
	if (!p) {
		char *av[] = { "t", "child", NULL }, *ev[] = { NULL };
		dup2(hold[0], 0);
		int keep = fd >= 0 ? fcntl(fd, F_DUPFD, 20) : -1;
		dup2(say[1], 3);
		for (int i = 4; i < 20; i++) close(i);
		if (keep >= 0) syscall(SYS_execveat, keep, "", av, ev, AT_EMPTY_PATH);
		else execve(path, av, ev);
		_exit(99);
	}
	close(say[1]);
	close(hold[0]);
	memset(out, 0, 2 * sizeof *out);
	if (read(say[0], out, 2 * sizeof *out) != (ssize_t)(2 * sizeof *out)) out[0].st_ino = 0;
	char link[64];
	snprintf(link, sizeof link, "/proc/%d/exe", (int)p);
	memset(other, 0, sizeof *other);
	stat(link, other);
	close(hold[1]);
	close(say[0]);
	waitpid(p, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static void exe_links(void)
{
	struct stat me, st[2], other;
	int fd = open("prog", O_CREAT | O_TRUNC | O_WRONLY, 0755);
	copy_self(fd);
	close(fd);
	want(!stat("prog", &me), "stat prog");

	/* by name, the plain case */
	want(run(-1, "./prog", st, &other) == 0, "run prog");
	want(same(&st[0], &me) && same(&st[1], &me) && same(&other, &me), "exe of a named program");

	/* a read-only clone of its mount, in no mount table */
	fd = open("prog", O_RDONLY);
	int tree = (int)syscall(SYS_open_tree, fd, "", 1 /* CLONE */ | O_CLOEXEC | AT_EMPTY_PATH);
	if (tree < 0 && (errno == EPERM || errno == ENOSYS)) {
		puts("skip: no open_tree here");
	} else {
		struct { unsigned long long set, clr, prop, userns; } a = { 1 /* RDONLY */, 0, 0, 0 };
		want(tree >= 0 && !syscall(SYS_mount_setattr, tree, "", AT_EMPTY_PATH, &a, sizeof a), "mount_setattr");
		want(run(tree, NULL, st, &other) == 2, "exe is on the read-only clone");
		want(same(&st[0], &me) && same(&st[1], &me), "exe through a detached mount");
		close(tree);
	}
	close(fd);

	/* replaced: another file has the name now */
	fd = open("prog", O_RDONLY);
	want(!rename("prog", "moved"), "rename");
	put("prog", "#!/bin/false\n", 0755);
	want(run(fd, NULL, st, &other) == 0, "run a renamed program by fd");
	want(same(&st[0], &me) && same(&st[1], &me), "exe of a replaced program");
	want(same(&other, &me), "another process's exe, replaced");

	/* removed */
	want(!unlink("moved"), "unlink");
	want(run(fd, NULL, st, &other) == 0, "run a removed program");
	want(same(&st[0], &me) && same(&st[1], &me) && same(&other, &me), "exe of a removed program");
	close(fd);

	/* never named */
	fd = memfd_create("prog", 0);
	copy_self(fd);
	want(!fstat(fd, &me), "fstat memfd");
	want(run(fd, NULL, st, &other) == 0, "run a memfd");
	want(st[0].st_ino == me.st_ino && st[1].st_ino == me.st_ino && st[1].st_size == me.st_size, "exe of a memfd");
	close(fd);
}

static void fd_links(void)
{
	struct stat a, b;
	char link[64], buf[8] = "";
	put("f", "first", 0644);
	int fd = open("f", O_RDONLY);
	want(!fstat(fd, &a), "fstat f");
	want(!rename("f", "g"), "rename f");
	put("f", "other", 0644);
	snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
	want(!stat(link, &b) && same(&a, &b), "stat of a renamed file's link");
	int r = open(link, O_RDWR);
	want(r >= 0 && read(r, buf, 5) == 5 && !memcmp(buf, "first", 5), "open of a renamed file's link");
	want(r >= 0 && pwrite(r, "FIRST", 5, 0) == 5 && pread(fd, buf, 5, 0) == 5 && !memcmp(buf, "FIRST", 5), "write through it");
	close(r);

	want(!unlink("g") && !stat(link, &b) && a.st_ino == b.st_ino && b.st_nlink == 0, "stat of a removed file's link");
	want(!chmod(link, 0600) && !fstat(fd, &b) && (b.st_mode & 0777) == 0600, "chmod through it");
	want(!truncate(link, 2) && !fstat(fd, &b) && b.st_size == 2, "truncate through it");
	want(!stat("f", &b) && (b.st_mode & 0777) == 0644 && b.st_size == 5, "the file with its old name is left alone");
	close(fd);

	/* a directory's link: the walk goes on where the directory is now */
	want(!mkdir("d", 0755) && !mkdir("d/s", 0755), "mkdir");
	put("d/s/x", "x", 0644);
	fd = open("d/s", O_RDONLY | O_DIRECTORY);
	want(!rename("d/s", "e"), "rename a directory");
	want(!mkdir("d/s", 0755), "mkdir again");
	snprintf(link, sizeof link, "/proc/self/fd/%d/x", fd);
	want(!stat(link, &b) && b.st_size == 1, "a name below a renamed directory's link");
	snprintf(link, sizeof link, "/proc/self/fd/%d/../f", fd);
	want(!stat(link, &b) && b.st_size == 5, "'..' of a renamed directory's link");
	snprintf(link, sizeof link, "/proc/self/fd/%d/new", fd);
	r = open(link, O_CREAT | O_EXCL | O_WRONLY, 0644);
	want(r >= 0 && !stat("e/new", &b), "a file made below it");
	close(r);
	close(fd);
}

/* a pipe behind links of any name, and behind another process's link */
static void pipe_links(void)
{
	struct stat a, b;
	char link[64], buf[8] = "";
	int p[2], s[2];
	want(!pipe(p) && !fstat(p[1], &a), "pipe");
	want(S_ISFIFO(a.st_mode) && (a.st_mode & 0777) == 0600 && a.st_uid == geteuid(), "a pipe is its maker's, mode 0600");
	snprintf(link, sizeof link, "/proc/self/fd/%d", p[1]);
	want(!symlink(link, "log1") && !symlink("log1", "log2"), "symlink");
	int w = open("log2", O_WRONLY | O_APPEND | O_CREAT, 0644);
	want(w >= 0 && write(w, "line", 4) == 4 && read(p[0], buf, 4) == 4 && !memcmp(buf, "line", 4), "a log file that leads to a pipe");
	close(w);
	want(!stat("log2", &b) && same(&a, &b), "stat of it");
	want(!chown("log2", 65534, 65534) && !fstat(p[1], &b) && b.st_uid == 65534 && b.st_gid == 65534, "chown of it");

	pid_t c = fork();
	if (!c) {
		pause();
		_exit(0);
	}
	snprintf(link, sizeof link, "/proc/%d/fd/%d", (int)c, p[1]);
	w = open(link, O_WRONLY);
	want(w >= 0 && write(w, "LINE", 4) == 4 && read(p[0], buf, 4) == 4 && !memcmp(buf, "LINE", 4), "another process's pipe");
	close(w);
	kill(c, SIGKILL);
	waitpid(c, NULL, 0);
	close(p[0]);
	close(p[1]);

	want(!socketpair(AF_UNIX, SOCK_STREAM, 0, s), "socketpair");
	snprintf(link, sizeof link, "/proc/self/fd/%d", s[0]);
	want(!stat(link, &b) && S_ISSOCK(b.st_mode), "stat of a socket's link");
	want(open(link, O_RDWR) == -1 && errno == ENXIO, "a socket's link opens nothing");
	close(s[0]);
	close(s[1]);
}

static void across_chroot(void)
{
	struct stat a, b;
	char link[64];
	put("out", "outside", 0644);
	int fd = open("out", O_RDONLY), dir = open(".", O_RDONLY | O_DIRECTORY);
	want(!fstat(fd, &a), "fstat out");
	want(!mkdir("jail", 0755) && !mkdir("jail/proc", 0755), "mkdir jail");
	pid_t p = fork();
	if (!p) {
		if (mount("proc", "jail/proc", "proc", 0, NULL) || chroot("jail") || chdir("/")) {
			puts("skip: no chroot here");
			_exit(0);
		}
		bad = 0;
		snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
		want(!stat(link, &b) && same(&a, &b), "stat of a file from outside the root");
		int r = open(link, O_RDONLY);
		want(r >= 0 && !fstat(r, &b) && same(&a, &b), "open of a file from outside the root");
		snprintf(link, sizeof link, "/proc/self/fd/%d/out", dir);
		want(!stat(link, &b) && same(&a, &b), "a name below a directory from outside the root");
		fflush(stdout);
		_exit(bad);
	}
	int st = 1;
	waitpid(p, &st, 0);
	want(st == 0, "across a chroot");
	umount2("jail/proc", MNT_DETACH);
	close(fd);
	close(dir);
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "child")) return child();
	char dir[] = "/tmp/exelinkXXXXXX";
	want(mkdtemp(dir) && !chdir(dir), "mkdtemp");
	exe_links();
	fd_links();
	pipe_links();
	across_chroot();
	want(!chdir("/"), "chdir");
	char cmd[64];
	snprintf(cmd, sizeof cmd, "rm -rf %s", dir);
	if (system(cmd)) bad |= 0;   /* no shell in the smallest guests */
	puts(bad ? "FAIL" : "OK");
	return bad;
}
