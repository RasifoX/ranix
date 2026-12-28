/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* binfmt_misc: a rule by magic (with a mask, at an offset) or by extension names
 * the program that runs a file; the flags P, O, C and F; the files of the rules;
 * who may write them. This program is the interpreter too: as bm_i* it prints what
 * it was given. Needs root; its rules are the machine's, so it takes all away. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define DIR "/proc/sys/fs/binfmt_misc/"
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("binfmt-fail line %d: ", __LINE__); printf(__VA_ARGS__); puts(""); } } while (0)

static int interpreter(int argc, char **argv)
{
	for (int i = 0; i < argc; i++) printf("[%s]", argv[i]);
	unsigned long fd = getauxval(AT_EXECFD);
	printf(" flags=%lu secure=%lu uid=%d euid=%d", getauxval(AT_FLAGS), getauxval(AT_SECURE), getuid(), geteuid());
	if (fd) {
		char b[3] = "";
		printf(" fd=%zd:%s", pread((int)fd, b, 2, 0), b);
		printf(" dump=%d", prctl(PR_GET_DUMPABLE));
	}
	puts("");
	return 0;
}

static int put(const char *path, const void *data, size_t n, mode_t mode)
{
	unlink(path);
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) return -1;
	int r = write(fd, data, n) == (ssize_t)n ? 0 : -1;
	close(fd);
	return r ? r : chmod(path, mode);
}

static int copy_self(const char *to)
{
	int in = open("/proc/self/exe", O_RDONLY), out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0755);
	static char b[65536];
	ssize_t n;
	while ((n = read(in, b, sizeof b)) > 0) if (write(out, b, (size_t)n) != n) return -1;
	close(in);
	close(out);
	return n ? -1 : chmod(to, 0755);
}

/* 0 or the errno of the write */
static int say(const char *file, const char *text)
{
	char p[300];
	snprintf(p, sizeof p, DIR "%s", file);
	int fd = open(p, O_WRONLY), e = 0;
	if (fd < 0) return errno;
	if (write(fd, text, strlen(text)) != (ssize_t)strlen(text)) e = errno;
	close(fd);
	return e;
}

static const char *look(const char *file)
{
	static char b[4096];
	char p[300];
	snprintf(p, sizeof p, DIR "%s", file);
	int fd = open(p, O_RDONLY);
	ssize_t n = fd < 0 ? -1 : read(fd, b, sizeof b - 1);
	if (n < 0) { snprintf(b, sizeof b, "errno %d", errno); n = (ssize_t)strlen(b); }
	b[n] = '\0';
	if (fd >= 0) close(fd);
	return b;
}

static int few;   /* run() leaves no descriptor free */

/* what path run with av prints, by user uid; "errno N" when it does not start */
static const char *run(uid_t uid, const char *path, char **av)
{
	static char b[8192];
	int p[2];
	size_t n = 0;
	if (pipe(p)) return "pipe";
	pid_t pid = fork();
	if (!pid) {
		dup2(p[1], 1);
		close(p[0]);
		close(p[1]);
		struct rlimit three = { 3, 3 };
		if (few && setrlimit(RLIMIT_NOFILE, &three)) _exit(1);
		if (uid && (setresgid(uid, uid, uid) || setresuid(uid, uid, uid))) _exit(1);
		execv(path, av);
		printf("errno %d\n", errno);
		fflush(stdout);
		_exit(1);
	}
	close(p[1]);
	for (ssize_t k; n < sizeof b - 1 && (k = read(p[0], b + n, sizeof b - 1 - n)) > 0; ) n += (size_t)k;
	b[n] = '\0';
	close(p[0]);
	waitpid(pid, NULL, 0);
	return b;
}

static void want(int line, const char *got, const char *exp)
{
	if (strcmp(got, exp)) { bad++; printf("binfmt-fail line %d: got %s, want %s\n", line, got, exp); }
}
#define WANT(got, exp) want(__LINE__, got, exp)
#define RUN(uid, path, ...) run(uid, path, (char *[]){ __VA_ARGS__, NULL })
#define PLAIN " flags=0 secure=0 uid=0 euid=0\n"
#define NOEXEC "errno 8\n"

/* rules come and go while others run a file of theirs: it runs right or not at all */
static void race(void)
{
	pid_t pid[4];
	for (int i = 0; i < 4; i++) if (!(pid[i] = fork())) {
		int wrong = 0;
		for (int k = 0; k < 150; k++) {
			const char *r = RUN(0, "/tmp/bm_a", "x", "y");
			if (strcmp(r, "[/tmp/bm_i][/tmp/bm_a][y]" PLAIN) && strcmp(r, NOEXEC)) wrong++;
		}
		_exit(wrong ? 1 : 0);
	}
	int left = 4, st, wrong = 0;
	while (left) {
		say("register", ":r:M::MZ::/tmp/bm_i:F");
		if (waitpid(-1, &st, WNOHANG) > 0) { left--; wrong += st != 0; }
		say("r", "-1");
	}
	CHECK(!wrong, "%d of 4 saw something else", wrong);
}

int main(int argc, char **argv)
{
	const char *base = strrchr(argv[0], '/');
	if (!strncmp(base ? base + 1 : argv[0], "bm_i", 4)) return interpreter(argc, argv);
	setvbuf(stdout, NULL, _IONBF, 0);
	if (getuid()) { puts("skip: needs root"); return 0; }
	umask(022);
	struct stat ds;   /* a small guest's / and /tmp may be root's alone; other users run files here */
	if (!stat("/", &ds) && !(ds.st_mode & 1)) chmod("/", 0755);
	if (!stat("/tmp", &ds) && !(ds.st_mode & 1)) chmod("/tmp", 01777);

	int ko = open("/bin/binfmt_misc.ko", O_RDONLY);   /* a module on the Linux this is compared with */
	if (ko >= 0) syscall(SYS_finit_module, ko, "", 0);
	int mounted = 0;
	if (access(DIR "status", F_OK)) {
		if (mount("binfmt_misc", DIR, "binfmt_misc", 0, NULL)) {
			if (errno == ENODEV) puts("skip: no binfmt_misc");
			else printf("binfmt-fail mount: %m\n");
			return 0;
		}
		mounted = 1;
	}
	WANT(look("status"), "enabled\n");
	struct statfs fs;   /* systemd-binfmt sets no rules where this is not binfmt_misc's number */
	CHECK(!statfs(DIR, &fs) && fs.f_type == 0x42494e4d, "statfs: type %lx", (unsigned long)fs.f_type);
	CHECK(!copy_self("/tmp/bm_i") && !copy_self("/tmp/bm_i2"), "copy: %m");
	CHECK(!put("/tmp/bm_a", "MZ\0\1more", 8, 0755) && !put("/tmp/bm_b", "ab\3\4MZ", 6, 0755) &&
	      !put("/tmp/bm_c.bmx", "text", 4, 0755) && !put("/tmp/bm_d", "MZ\7\1", 4, 0755), "files: %m");

	/* what is no rule */
	static const char *const wrong[] = {
		"MZ", ":a:M::MZ::/tmp/bm_i", "::M::MZ::/tmp/bm_i:", ":a/b:M::MZ::/tmp/bm_i:", ":..:M::MZ::/tmp/bm_i:", ":a:X::MZ::/tmp/bm_i:",
		":a:M::::/tmp/bm_i:", ":a:M:300:MZ::/tmp/bm_i:", ":a:M:1x:MZ::/tmp/bm_i:", ":a:M:-1:MZ::/tmp/bm_i:", ":a:M::MZ:\\xff:/tmp/bm_i:",
		":a:M::MZ:::", ":a:M::MZ::/tmp/bm_i:X", ":a:E::::/tmp/bm_i:", ":a:E::b/c::/tmp/bm_i:", ":a:MM::MZ::/tmp/bm_i:", ":a:M::MZ::/tmp/bm_i:\nP",
	};
	for (unsigned i = 0; i < sizeof wrong / sizeof *wrong; i++) {
		int e = say("register", wrong[i]);
		CHECK(e == EINVAL, "'%s': errno %d", wrong[i], e);
	}
	char big[2100] = ":a:M::MZ::/", ip[2100];
	memset(ip, 'i', 128);
	ip[128] = '\0';
	snprintf(big, sizeof big, ":a:M::MZ::/%s:", ip);
	int le = say("register", big);   /* more than the 127 characters documented; Linux 6.1 takes them */
	CHECK(le == EINVAL || !le, "a long interpreter: errno %d", le);
	if (!le) say("a", "-1");
	memset(big + 11, 'j', 2000);
	big[2011] = '\0';
	CHECK(say("register", big) == EINVAL, "a long rule");
	WANT(RUN(0, "/tmp/bm_a", "x"), NOEXEC);

	/* by magic */
	CHECK(!say("register", ":mz:M::MZ::/tmp/bm_i:"), "register: %m");
	CHECK(say("register", ":mz:M::XY::/tmp/bm_i:") == EEXIST, "twice");
	WANT(look("mz"), "enabled\ninterpreter /tmp/bm_i\nflags: \noffset 0\nmagic 4d5a\n");
	WANT(RUN(0, "/tmp/bm_a", "x", "two words", "", "\xc5\x9f\xc4\xb1k \xe6\x97\xa5"),
	     "[/tmp/bm_i][/tmp/bm_a][two words][][\xc5\x9f\xc4\xb1k \xe6\x97\xa5]" PLAIN);
	WANT(RUN(1000, "/tmp/bm_a", "x"), "[/tmp/bm_i][/tmp/bm_a] flags=0 secure=0 uid=1000 euid=1000\n");
	CHECK(!chdir("/tmp"), "%m");
	WANT(RUN(0, "./bm_a", "x"), "[/tmp/bm_i][./bm_a]" PLAIN);   /* its name as it was given */
	WANT(RUN(0, "/tmp/bm_b", "x"), NOEXEC);
	chmod("/tmp/bm_a", 0644);
	WANT(RUN(0, "/tmp/bm_a", "x"), "errno 13\n");
	chmod("/tmp/bm_a", 0755);

	/* the newest rule first; off, on, away */
	CHECK(!say("register", ",new,M,,MZ,,/tmp/bm_i2,\n"), "another delimiter");
	WANT(RUN(0, "/tmp/bm_a", "x"), "[/tmp/bm_i2][/tmp/bm_a]" PLAIN);
	CHECK(!say("new", "0"), "off");
	CHECK(!strncmp(look("new"), "disabled\n", 9), "%s", look("new"));
	WANT(RUN(0, "/tmp/bm_a", "x"), "[/tmp/bm_i][/tmp/bm_a]" PLAIN);
	CHECK(!say("new", "1\n"), "on");
	WANT(RUN(0, "/tmp/bm_a", "x"), "[/tmp/bm_i2][/tmp/bm_a]" PLAIN);
	CHECK(say("new", "2") == EINVAL && say("status", "x") == EINVAL, "2");
	CHECK(!say("new", "-1"), "away");
	WANT(look("new"), "errno 2");
	CHECK(!say("status", "0"), "all off");
	WANT(look("status"), "disabled\n");
	WANT(RUN(0, "/tmp/bm_a", "x"), NOEXEC);
	CHECK(!say("status", "1"), "all on");
	WANT(RUN(0, "/tmp/bm_a", "x"), "[/tmp/bm_i][/tmp/bm_a]" PLAIN);

	/* a script run by such a file, and that by a script */
	CHECK(!put("/tmp/bm_s", "#!/tmp/bm_a opt\n", 16, 0755), "%m");
	WANT(RUN(0, "/tmp/bm_s", "x", "y"), "[/tmp/bm_i][/tmp/bm_a][opt][/tmp/bm_s][y]" PLAIN);

	/* only root changes rules */
	pid_t pid = fork();
	if (!pid) {
		if (setresuid(1000, 1000, 1000)) _exit(9);
		_exit(say("register", ":u:M::QQ::/tmp/bm_i:") == EACCES && say("mz", "-1") == EACCES && say("status", "0") == EACCES ? 0 : 1);
	}
	int st;
	waitpid(pid, &st, 0);
	CHECK(!st, "user 1000 wrote: %x", st);
	/* nor the root of a user namespace, in any way */
	pid = fork();
	if (!pid) {
		if (setresgid(1000, 1000, 1000) || setresuid(1000, 1000, 1000)) _exit(9);
		prctl(PR_SET_DUMPABLE, 1);   /* its files in /proc are its own again */
		if (unshare(CLONE_NEWUSER)) { printf("skip: no user namespace: %m\n"); _exit(0); }
		int f = open("/proc/self/uid_map", O_WRONLY);
		if (f < 0 || write(f, "0 1000 1", 8) != 8) { printf("uid_map: %m\n"); _exit(8); }
		_exit(say("register", ":u:M::QQ::/tmp/bm_i:") == EACCES && say("status", "0") == EACCES ? 0 : 1);
	}
	waitpid(pid, &st, 0);
	CHECK(!st, "root of a user namespace wrote: %x", st);
	CHECK(!say("status", "-1"), "all away");
	WANT(look("mz"), "errno 2");
	WANT(RUN(0, "/tmp/bm_a", "x"), NOEXEC);

	/* mask, offset, extension */
	CHECK(!say("register", ":m:M:0:MZ\\x00\\x01:\\xff\\xff\\x00\\xff:/tmp/bm_i:"), "mask");
	WANT(look("m"), "enabled\ninterpreter /tmp/bm_i\nflags: \noffset 0\nmagic 4d5a0001\nmask ffff00ff\n");
	WANT(RUN(0, "/tmp/bm_d", "x"), "[/tmp/bm_i][/tmp/bm_d]" PLAIN);
	CHECK(!put("/tmp/bm_e", "MZ\7\2", 4, 0755), "%m");
	WANT(RUN(0, "/tmp/bm_e", "x"), NOEXEC);
	CHECK(!say("register", ":o:M:4:MZ::/tmp/bm_i:"), "offset");
	WANT(RUN(0, "/tmp/bm_b", "x"), "[/tmp/bm_i][/tmp/bm_b]" PLAIN);
	CHECK(!say("register", ":e:E::bmx::/tmp/bm_i:"), "extension");
	WANT(look("e"), "enabled\ninterpreter /tmp/bm_i\nflags: \nextension .bmx\n");
	WANT(RUN(0, "/tmp/bm_c.bmx", "x"), "[/tmp/bm_i][/tmp/bm_c.bmx]" PLAIN);
	CHECK(!put("/tmp/bm_cbmx", "text", 4, 0755), "%m");
	WANT(RUN(0, "/tmp/bm_cbmx", "x"), NOEXEC);
	/* past the end of a short file there are zeros */
	CHECK(!say("register", ":z:M::ZQ\\x00\\x00::/tmp/bm_i:") && !put("/tmp/bm_z", "ZQ", 2, 0755), "%m");
	WANT(RUN(0, "/tmp/bm_z", "x"), "[/tmp/bm_i][/tmp/bm_z]" PLAIN);
	say("status", "-1");

	/* P: argv[0] as well */
	CHECK(!say("register", ":p:M::MZ::/tmp/bm_i:P"), "P");
	WANT(RUN(0, "/tmp/bm_a", "zero", "one"), "[/tmp/bm_i][/tmp/bm_a][zero][one] flags=1 secure=0 uid=0 euid=0\n");
	WANT(RUN(0, "/tmp/bm_s", "x", "y"), "[/tmp/bm_i][/tmp/bm_a][/tmp/bm_a][opt][/tmp/bm_s][y] flags=1 secure=0 uid=0 euid=0\n");
	say("p", "-1");

	/* O: the file open, one its user may not read too; then nobody may look into the process */
	CHECK(!say("register", ":o:M::MZ::/tmp/bm_i:O"), "O");
	WANT(RUN(1000, "/tmp/bm_a", "x"), "[/tmp/bm_i][/tmp/bm_a] flags=0 secure=0 uid=1000 euid=1000 fd=2:MZ dump=1\n");
	chmod("/tmp/bm_a", 0711);
	WANT(RUN(1000, "/tmp/bm_a", "x"), "[/tmp/bm_i][/tmp/bm_a] flags=0 secure=0 uid=1000 euid=1000 fd=2:MZ dump=0\n");
	/* no descriptor to be had: it does not start (Linux kills it, this kernel says EMFILE) */
	few = 1;
	const char *none = RUN(0, "/tmp/bm_a", "x");
	few = 0;
	CHECK(!*none || !strcmp(none, "errno 24\n"), "no descriptor left: %s", none);
	/* the file's set-user-ID bit counts only with C */
	chown("/tmp/bm_a", 1234, 1234);
	chmod("/tmp/bm_a", 04755);
	WANT(RUN(1000, "/tmp/bm_a", "x"), "[/tmp/bm_i][/tmp/bm_a] flags=0 secure=0 uid=1000 euid=1000 fd=2:MZ dump=1\n");
	say("o", "-1");
	CHECK(!say("register", ":c:M::MZ::/tmp/bm_i:C"), "C");
	CHECK(strstr(look("c"), "flags: OC\n") != NULL, "%s", look("c"));
	WANT(RUN(1000, "/tmp/bm_a", "x"), "[/tmp/bm_i][/tmp/bm_a] flags=0 secure=1 uid=1000 euid=1234 fd=2:MZ dump=0\n");
	say("c", "-1");
	chown("/tmp/bm_a", 0, 0);
	chmod("/tmp/bm_a", 0755);

	/* F: the interpreter as it was, though the name is gone */
	CHECK(say("register", ":f:M::MZ::/tmp/bm_none:F") == ENOENT, "F, no such file");
	CHECK(!say("register", ":f:M::MZ::/tmp/bm_i2:F"), "F");
	unlink("/tmp/bm_i2");
	WANT(RUN(0, "/tmp/bm_a", "x"), "[/tmp/bm_i2][/tmp/bm_a]" PLAIN);
	say("f", "-1");
	CHECK(!say("register", ":g:M::MZ::/tmp/bm_i2:"), "no F");
	WANT(RUN(0, "/tmp/bm_a", "x"), "errno 2\n");
	say("g", "-1");

	/* an interpreter that is its own rule's: an end all the same */
	CHECK(!say("register", ":l:M::MZ::/tmp/bm_a:"), "loop");
	WANT(RUN(0, "/tmp/bm_a", "x"), "errno 40\n");
	say("l", "-1");

	/* many rules: all taken, or a clear end */
	for (int i = 0; i < 300; i++) {
		char t[80];
		snprintf(t, sizeof t, ":n%d:M::Q%d::/tmp/bm_i:", i, i);
		int e = say("register", t);
		if (e) { CHECK(e == ENOSPC && i >= 100, "rule %d: errno %d", i, e); break; }
	}
	say("status", "-1");
	race();
	say("status", "-1");
	if (mounted) umount(DIR);
	if (!bad) puts("OK");
	return 0;
}
