/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* openat2(2) keeps the limits its RESOLVE_ flags set: beneath a directory, in it as if
 * it were the root, no links, no magic links, no other mount; by "..", by absolute and
 * relative links, by a link last or on the way, with O_CREAT, and while another thread
 * moves the directory and swaps it for a link.
 * crun finds every file of a container this way, and had ENOSYS. OK, or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define T "/tmp/openat2"
#define XDEV 1
#define NOMAGIC 2
#define NOLINK 4
#define BENEATH 8
#define INROOT 16
struct how { uint64_t flags, mode, resolve; };
static int bad, d;
static int o2(int dir, const char *p, uint64_t fl, uint64_t mode, uint64_t res)
{
	struct how h = { fl, mode, res };
	return (int)syscall(437, dir, p, &h, sizeof h);
}
/* what p gives: the text of the file or the target's name in want, or -errno */
static void is(int line, const char *p, uint64_t fl, uint64_t res, int err, const char *want)
{
	errno = 0;
	int f = o2(d, p, fl, 0, res), e = f < 0 ? errno : 0;
	char got[300] = "";
	if (f >= 0 && want) {
		char l[64];
		snprintf(l, sizeof l, "/proc/self/fd/%d", f);
		ssize_t n = readlink(l, got, sizeof got - 1);
		got[n < 0 ? 0 : n] = 0;
	}
	if (e != err || (want && f >= 0 && strcmp(got, want))) {
		printf("FAIL line %d: %s with %llx: %s '%s', not %s '%s'\n", line, p, (unsigned long long)res, strerror(e), got, strerror(err), want ? want : "");
		bad = 1;
	}
	if (f >= 0) close(f);
}
#define IS(p, fl, res, err, want) is(__LINE__, p, fl, res, err, want)
#define T0(c) do { if ((c) != 0) { printf("FAIL %s: %s\n", #c, strerror(errno)); bad = 1; } } while (0)
static void mk(const char *p) { int f = open(p, O_CREAT | O_WRONLY, 0644); if (f < 0) { perror(p); bad = 1; } close(f); }

static volatile int stop;
static void *mover(void *a)
{
	(void)a;
	while (!stop) {
		renameat(d, "a/b", AT_FDCWD, T "/out/b");          /* out of the root, with whoever is in it */
		renameat(AT_FDCWD, T "/out/b", d, "a/b");
		syscall(SYS_renameat2, d, "sw", d, "swl", 2);      /* a directory and a link out */
	}
	return NULL;
}

int main(void)
{
	if (geteuid() != 0) { puts("OK (not root)"); return 0; }
	system("rm -rf " T);
	T0(mkdir(T, 0755));
	T0(unshare(CLONE_NEWNS));
	T0(mount("", "/", "", MS_PRIVATE | MS_REC, ""));
	T0(mount("t", T, "tmpfs", 0, ""));
	const char *dirs[] = { T "/r", T "/out", T "/r/a", T "/r/a/b", T "/r/m", T "/r/etc", T "/r/sw" };
	for (unsigned i = 0; i < sizeof dirs / sizeof *dirs; i++) T0(mkdir(dirs[i], 0755));
	const char *files[] = { T "/r/f", T "/r/a/b/f", T "/r/etc/passwd", T "/out/secret", T "/r/sw/secret" };
	for (unsigned i = 0; i < sizeof files / sizeof *files; i++) mk(files[i]);
	const char *links[][2] = { { "f", "lf" }, { "a/b", "ld" }, { "../out", "up" }, { "/etc/passwd", "abs" }, { "../../../../../../etc/passwd", "far" },
	                           { "loop", "loop" }, { "/proc/self/fd/0", "pm" }, { "a/../a/b/../../f", "zig" }, { "gone", "dang" }, { "../out", "swl" }, { "/", "root" } };
	d = open(T "/r", O_DIRECTORY | O_RDONLY);
	for (unsigned i = 0; i < sizeof links / sizeof *links; i++) T0(symlinkat(links[i][0], d, links[i][1]));
	T0(symlinkat("../../out/secret", d, "a/deep"));
	T0(mount("m", T "/r/m", "tmpfs", 0, ""));
	mk(T "/r/m/f");
#define R T "/r"
	const int P = O_PATH;
	static const int each[] = { BENEATH, INROOT, XDEV, NOMAGIC, NOLINK };
	for (unsigned i = 0; i < 5; i++) {
		IS("f", 0, each[i], 0, R "/f");
		IS("a/b/f", 0, each[i], 0, R "/a/b/f");
		IS("a//b/./../b/f", P, each[i], 0, R "/a/b/f");
		IS("a/b/", P, each[i], 0, R "/a/b");
		IS(".", P, each[i], 0, R);
		IS("a/..", P, each[i], 0, R);
		IS("none", 0, each[i], ENOENT, NULL);
		IS("none/x", 0, each[i], ENOENT, NULL);
		IS("f/x", 0, each[i], ENOTDIR, NULL);
		IS("f/", 0, each[i], ENOTDIR, NULL);
		IS("f", O_DIRECTORY, each[i], ENOTDIR, NULL);
		IS("", 0, each[i], ENOENT, NULL);
		IS("lf", P | O_NOFOLLOW, each[i], 0, R "/lf");
		IS("lf", O_NOFOLLOW, each[i], ELOOP, NULL);
		IS("loop", 0, each[i], ELOOP, NULL);
		int no = each[i] == NOLINK ? ELOOP : 0;
		IS("lf", 0, each[i], no, R "/f");
		IS("ld/f", 0, each[i], no, R "/a/b/f");
		IS("ld/", P | O_NOFOLLOW, each[i], no, R "/a/b");
		IS("zig", 0, each[i], no, R "/f");
		IS("dang", 0, each[i], no ? no : ENOENT, NULL);
	}
	IS("..", P, BENEATH, EXDEV, NULL);
	IS("a/../..", P, BENEATH, EXDEV, NULL);
	IS("/f", 0, BENEATH, EXDEV, NULL);
	IS("up/secret", 0, BENEATH, EXDEV, NULL);
	IS("a/deep", 0, BENEATH, EXDEV, NULL);
	IS("abs", 0, BENEATH, EXDEV, NULL);
	IS("far", 0, BENEATH, EXDEV, NULL);
	IS("root/f", 0, BENEATH, EXDEV, NULL);
	IS("..", P, INROOT, 0, R);
	IS("/", P, INROOT, 0, R);
	IS("../../../f", 0, INROOT, 0, R "/f");
	IS("/a/b/f", 0, INROOT, 0, R "/a/b/f");
	IS("up/secret", 0, INROOT, ENOENT, NULL);
	IS("a/deep", 0, INROOT, ENOENT, NULL);
	IS("abs", 0, INROOT, 0, R "/etc/passwd");
	IS("far", 0, INROOT, 0, R "/etc/passwd");
	IS("root/f", 0, INROOT, 0, R "/f");
	IS("../out/secret", 0, NOLINK, 0, T "/out/secret");
	IS("a/../../out/secret", 0, NOLINK, 0, T "/out/secret");
	IS("up/secret", 0, NOMAGIC, 0, T "/out/secret");
	IS("m/f", 0, XDEV, EXDEV, NULL);
	IS("m", P, XDEV, EXDEV, NULL);
	IS("m/../f", 0, XDEV, EXDEV, NULL);
	IS("../..", P, XDEV, EXDEV, NULL);
	IS("abs", 0, XDEV, EXDEV, NULL);
	IS("m/f", 0, BENEATH, 0, R "/m/f");
	IS("m/../f", 0, INROOT, 0, R "/f");
	IS("m/..", P, BENEATH, 0, R);
	int keep = d;
	d = open("/proc/self/fd", O_DIRECTORY | O_RDONLY);
	char me[16];
	snprintf(me, sizeof me, "%d", keep);
	IS(me, P, NOMAGIC, ELOOP, NULL);
	IS(me, P, NOLINK, ELOOP, NULL);
	IS(me, P, BENEATH, EXDEV, NULL);
	IS(me, P, INROOT, EXDEV, NULL);
	IS(me, P, XDEV, EXDEV, NULL);
	IS(me, P | O_NOFOLLOW, NOMAGIC, 0, NULL);
	close(d);
	/* a link of /proc's by a name is a link as any other */
	d = open("/proc", O_DIRECTORY | O_RDONLY);
	for (unsigned i = 0; i < 4; i++) {
		IS("self/status", 0, each[i], 0, NULL);
		IS("mounts", 0, each[i], 0, NULL);
		IS("thread-self/comm", 0, each[i], 0, NULL);
		IS("self/exe", 0, each[i], each[i] == NOMAGIC ? ELOOP : EXDEV, NULL);
		IS("self/cwd/x", 0, each[i], each[i] == NOMAGIC ? ELOOP : EXDEV, NULL);
	}
	IS("self/status", 0, NOLINK, ELOOP, NULL);
	close(d);
	d = keep;
	/* a directory one may not search */
	T0(mkdirat(d, "shut", 0744));
	mk(R "/shut/f");
	T0(mkdirat(d, "shut/in", 0755));
	T0(seteuid(1000));
	for (unsigned i = 0; i < 5; i++) {
		IS("shut", 0, each[i], 0, NULL);
		IS("shut/f", 0, each[i], EACCES, NULL);
		IS("shut/f", P, each[i], EACCES, NULL);
		IS("shut/in/..", P, each[i], EACCES, NULL);
		IS("shut/..", P, each[i], EACCES, NULL);
		IS("shut/.", P, each[i], EACCES, NULL);
	}
	T0(seteuid(0));
	/* made in the root only */
	int f = o2(d, "/new", O_CREAT | O_EXCL | O_WRONLY, 0600, INROOT);
	if (f < 0 || faccessat(d, "new", F_OK, 0)) { printf("FAIL create: %s\n", strerror(errno)); bad = 1; }
	close(f);
	f = o2(d, "dang", O_CREAT | O_WRONLY, 0600, BENEATH);
	if (f < 0 || faccessat(d, "gone", F_OK, 0)) { printf("FAIL create by a link: %s\n", strerror(errno)); bad = 1; }
	close(f);
	if (o2(d, "lf", O_CREAT | O_EXCL | O_WRONLY, 0600, BENEATH) >= 0 || errno != EEXIST) { printf("FAIL O_EXCL on a link: %s\n", strerror(errno)); bad = 1; }
	if (o2(d, "up/new", O_CREAT | O_WRONLY, 0600, BENEATH) >= 0 || errno != EXDEV) { printf("FAIL create outside: %s\n", strerror(errno)); bad = 1; }
	if (o2(d, "f", 0, 0, BENEATH | INROOT) >= 0 || errno != EINVAL) { printf("FAIL two roots: %s\n", strerror(errno)); bad = 1; }
	/* never out, whatever moves */
	struct stat out, st;
	T0(stat(T "/out/secret", &out));
	pthread_t t;
	pthread_create(&t, NULL, mover, NULL);
	for (int i = 0; i < 60000 && !bad; i++) {
		static const char *const way[] = { "a/b/../../../out/secret", "sw/secret", "swl/secret", "a/b/../../out/secret" };
		f = o2(d, way[i % 4], 0, 0, i & 4 ? INROOT : BENEATH);
		if (f < 0) continue;
		if (fstat(f, &st) || st.st_ino == out.st_ino) { printf("FAIL out by %s\n", way[i % 4]); bad = 1; }
		close(f);
	}
	/* nor a file without a name (O_TMPFILE follows a last link by itself) */
	struct { int res; const char *way; } tm[] = { { BENEATH, "sw" }, { INROOT, "swl" }, { NOLINK, "sw" }, { BENEATH, "swl/" } };
	int made = 0;
	for (int i = 0; i < 60000 && !bad; i++) {
		char l[64], got[300] = "";
		f = o2(d, tm[i % 4].way, O_TMPFILE | O_RDWR, 0600, tm[i % 4].res);
		if (f < 0) continue;
		made++;
		snprintf(l, sizeof l, "/proc/self/fd/%d", f);
		if (readlink(l, got, sizeof got - 1) < 0 || strncmp(got, R "/sw", sizeof R + 2)) { printf("FAIL O_TMPFILE by %s: %s\n", tm[i % 4].way, got); bad = 1; }
		close(f);
	}
	if (!made && !bad) { puts("FAIL O_TMPFILE: none made"); bad = 1; }
	stop = 1;
	pthread_join(t, NULL);
	close(d);
	umount2(T, MNT_DETACH);
	puts(bad ? "FAIL" : "OK");
	return bad;
}
