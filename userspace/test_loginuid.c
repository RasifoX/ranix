/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /proc/PID/loginuid and sessionid: who logged in, kept through su, sudo and
 * exec. pam_loginuid writes the first one at every login, systemd-logind names
 * its sessions after the second, getlogin(3) reads the first. A task without
 * one may take any; with one it takes CAP_AUDIT_CONTROL. Run as root. */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define NONE   "4294967295"
#define NOBODY 65534

static int bad;
#define FAIL(...) do { bad = 1; printf("FAIL " __VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)

static const char *rd(const char *path)
{
	static char b[4][32];
	static int k;
	char *s = b[k++ & 3];
	int fd = open(path, O_RDONLY);
	ssize_t n = fd < 0 ? -1 : read(fd, s, 31);
	if (n < 0) snprintf(s, 32, "%s", strerror(errno));
	else s[n] = 0;
	if (fd >= 0) close(fd);
	return s;
}

static int wr(const char *path, const char *text, off_t at)   /* 0 or errno */
{
	int fd = open(path, O_WRONLY);
	if (fd < 0) return errno;
	ssize_t n = at ? pwrite(fd, text, strlen(text), at) : write(fd, text, strlen(text));
	int e = n < 0 ? errno : n == (ssize_t)strlen(text) ? 0 : -1;
	close(fd);
	return e;
}

static void want(const char *what, const char *got, const char *exp)
{
	if (strcmp(got, exp)) FAIL("%s: \"%s\", want \"%s\"", what, got, exp);
}

static void want_err(const char *what, int got, int exp)
{
	if (got != exp) FAIL("%s: %s, want %s", what, got ? strerror(got) : "no error", exp ? strerror(exp) : "no error");
}

static void wait_ok(const char *what, pid_t p)
{
	int st;
	if (waitpid(p, &st, 0) != p || st) FAIL("%s: status %x", what, st);
}

#define IN_CHILD(what, body) do { fflush(stdout); pid_t p_ = fork(); if (!p_) { body; fflush(stdout); _exit(bad); } wait_ok(what, p_); } while (0)

static void *thread(void *arg)
{
	(void)arg;
	want_err("a thread writes its own", wr("/proc/thread-self/loginuid", "77", 0), 0);
	want("the thread's own", rd("/proc/thread-self/loginuid"), "77");
	want_err("a thread writes its leader's", wr("/proc/self/loginuid", "78", 0), EPERM);
	return NULL;
}

static void as_root(void)
{
	want_err("root clears its own", wr("/proc/self/loginuid", NONE, 0), 0);
	want("cleared", rd("/proc/self/loginuid"), NONE);
	want("no session either", rd("/proc/self/sessionid"), NONE);

	want_err("the first login", wr("/proc/self/loginuid", "1000", 0), 0);
	want("loginuid", rd("/proc/self/loginuid"), "1000");
	unsigned long first = strtoul(rd("/proc/self/sessionid"), NULL, 10);
	if (first == 4294967295UL || !first) FAIL("a login has session %lu", first);
	want_err("a second one, with a newline", wr("/proc/self/loginuid", "1001\n", 0), 0);
	unsigned long second = strtoul(rd("/proc/self/sessionid"), NULL, 10);
	if (second <= first || second == 4294967295UL) FAIL("the second session is %lu after %lu", second, first);
	IN_CHILD("a child", {
		char ses[32];
		snprintf(ses, sizeof ses, "%lu", second);
		want("a child's loginuid", rd("/proc/self/loginuid"), "1001");
		want("a child's sessionid", rd("/proc/self/sessionid"), ses);
	});

	static const struct { const char *text; int err; } odd[] = {
		{ "abc", EINVAL }, { "-1", EINVAL }, { "12 ", EINVAL }, { "", EINVAL }, { "\n", EINVAL }, { "12\n\n", EINVAL },
		{ "4294967296", ERANGE }, { "99999999999999999999999", ERANGE }, { "0x10", EINVAL }, { "+5", 0 }, { "007", 0 },
	};
	for (unsigned i = 0; i < sizeof odd / sizeof odd[0]; i++) {
		int fd = open("/proc/self/loginuid", O_WRONLY), e = 0;
		char what[48];
		if (odd[i].text[0] && write(fd, odd[i].text, strlen(odd[i].text)) < 0) e = errno;
		if (!odd[i].text[0]) e = EINVAL;      /* an empty write is not compared: libc and kernel agree on 0 */
		close(fd);
		snprintf(what, sizeof what, "writing \"%.24s\"", odd[i].text);
		want_err(what, e, odd[i].err);
	}
	want("the last good one", rd("/proc/self/loginuid"), "7");
	want_err("not from the start", wr("/proc/self/loginuid", "5", 1), EINVAL);
	int two = open("/proc/self/loginuid", O_WRONLY);
	if (write(two, "8", 1) != 1 || write(two, "9", 1) != 1) FAIL("two writes through one file: %s", strerror(errno));
	close(two);
	want("the second of them", rd("/proc/self/loginuid"), "9");

	char path[64];
	snprintf(path, sizeof path, "/proc/%d/loginuid", getppid());
	want_err("another process's", wr(path, "5", 0), EPERM);
	want_err("sessionid is read only", wr("/proc/self/sessionid", "5", 0), EINVAL);

	pthread_t t;
	want_err("reset", wr("/proc/self/loginuid", "1002", 0), 0);
	if (pthread_create(&t, NULL, thread, NULL)) FAIL("no thread");
	else pthread_join(t, NULL);
	want("the leader's after its thread's", rd("/proc/self/loginuid"), "1002");
}

static void as_user(void)
{
	want_err("cleared by root", wr("/proc/self/loginuid", NONE, 0), 0);
	if (setgid(NOBODY) || setuid(NOBODY)) { FAIL("no other user"); return; }
	prctl(PR_SET_DUMPABLE, 1);                      /* its /proc files are its own again */
	want_err("a user without one takes one", wr("/proc/self/loginuid", "12", 0), 0);
	want("taken", rd("/proc/self/loginuid"), "12");
	want_err("a user changes it", wr("/proc/self/loginuid", "13", 0), EPERM);
	want_err("a user clears it", wr("/proc/self/loginuid", NONE, 0), EPERM);
	want("still", rd("/proc/self/loginuid"), "12");
	want("another's can be read", rd("/proc/1/sessionid"), NONE);
}

/* pam_loginuid's own steps: read the old one, back to the start, cut, write */
static void as_pam(void)
{
	char b[32];
	want_err("cleared", wr("/proc/self/loginuid", NONE, 0), 0);
	int fd = open("/proc/self/loginuid", O_NOFOLLOW | O_RDWR);
	if (fd < 0) { FAIL("open to read and write: %s", strerror(errno)); return; }
	if (read(fd, b, sizeof b) <= 0) FAIL("read: %s", strerror(errno));
	if (lseek(fd, 0, SEEK_SET) != 0) FAIL("lseek: %s", strerror(errno));
	if (ftruncate(fd, 0)) FAIL("ftruncate: %s", strerror(errno));
	if (write(fd, "1000", 4) != 4) FAIL("write: %s", strerror(errno));
	close(fd);
	want("as pam_loginuid writes it", rd("/proc/self/loginuid"), "1000");
}

/* Files without a length to set take one and stay as they are; what may not be
 * written, or is no regular file, still says so. */
static void lengths(void)
{
	static const char *const f[] = { "/proc/sys/kernel/hostname", "/proc/self/comm", "/sys/fs/cgroup/cgroup.subtree_control",
	                                 "/sys/class/net/lo/mtu" };
	for (unsigned i = 0; i < sizeof f / sizeof *f; i++) {
		char was[256];
		int fd = open(f[i], O_RDWR);
		if (fd < 0) { printf("note: %s: %s\n", f[i], strerror(errno)); continue; }
		snprintf(was, sizeof was, "%s", rd(f[i]));
		if (ftruncate(fd, 0)) FAIL("ftruncate of %s: %s", f[i], strerror(errno));
		if (truncate(f[i], 0)) FAIL("truncate of %s: %s", f[i], strerror(errno));
		want(f[i], rd(f[i]), was);
		close(fd);
		if ((fd = open(f[i], O_RDONLY)) >= 0) {
			if (ftruncate(fd, 0) != -1 || errno != EINVAL) FAIL("%s cut through a file open for reading", f[i]);
			close(fd);
		}
	}
	int p[2], n = open("/dev/null", O_RDWR);
	if (pipe(p)) FAIL("pipe: %s", strerror(errno));
	else if (ftruncate(p[1], 0) != -1 || errno != EINVAL) FAIL("a pipe was cut");
	if (n >= 0 && (ftruncate(n, 0) != -1 || errno != EINVAL)) FAIL("/dev/null was cut");
	if (truncate("/dev/null", 0) != -1 || errno != EINVAL) FAIL("/dev/null was cut by its name");
	if (truncate("/proc/self", 0) != -1 || errno != EISDIR) FAIL("a directory of /proc was cut");
}

int main(int argc, char **argv)
{
	if (argc > 1) {                                 /* after exec */
		want("loginuid after exec", rd("/proc/self/loginuid"), argv[1]);
		return bad;
	}
	struct stat st;
	if (stat("/proc/self/loginuid", &st) || (st.st_mode & 07777) != 0644) FAIL("loginuid's mode is %o", st.st_mode & 07777);
	if (stat("/proc/self/sessionid", &st) || (st.st_mode & 07777) != 0444) FAIL("sessionid's mode is %o", st.st_mode & 07777);
	IN_CHILD("as root", as_root());
	IN_CHILD("as a user", as_user());
	IN_CHILD("as pam_loginuid", as_pam());
	IN_CHILD("lengths", lengths());
	IN_CHILD("exec", {
		want_err("before exec", wr("/proc/self/loginuid", "42", 0), 0);
		execl("/proc/self/exe", "test_loginuid", "42", (char *)NULL);
		FAIL("exec: %s", strerror(errno));
	});
	puts(bad ? "FAIL" : "OK");
	return bad;
}
