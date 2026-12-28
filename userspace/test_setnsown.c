/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* setns(2) by an ordinary user: between the network and UTS namespaces made in its own
 * user namespace, and not into the machine's, another user namespace's, or without
 * CAP_SYS_ADMIN. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static int file(const char *kind)
{
	char p[64];
	snprintf(p, sizeof p, "/proc/self/ns/%s", kind);
	return open(p, O_RDONLY | O_CLOEXEC);
}
static int join(int fd, int flag) { return setns(fd, flag) ? errno : 0; }
static int in(const char *kind, int fd)
{
	struct stat a, b;
	int f = file(kind), same = !fstat(f, &a) && !fstat(fd, &b) && a.st_ino == b.st_ino;
	close(f);
	return same;
}
static int apart(int (*what)(const char *, int, int, int), const char *kind, int flag, int a, int b)
{
	int s;
	fflush(stdout);
	pid_t p = fork();
	if (!p) _exit(what(kind, flag, a, b));
	waitpid(p, &s, 0);
	return s;
}
static int deeper(const char *kind, int flag, int a, int b)   /* from a user namespace below: a's owner is above it */
{
	(void)b;
	return unshare(CLONE_NEWUSER) ? 9 : join(a, flag) != EPERM || in(kind, a);
}
static int without(const char *kind, int flag, int a, int b)
{
	struct __user_cap_header_struct h = { _LINUX_CAPABILITY_VERSION_3, 0 };
	struct __user_cap_data_struct d[2];
	(void)b;
	if (syscall(SYS_capget, &h, d)) return 9;
	d[0].effective &= ~(1u << CAP_SYS_ADMIN);
	return syscall(SYS_capset, &h, d) ? 8 : join(a, flag) != EPERM || in(kind, a);
}

static int say(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY), ok = write(fd, text, strlen(text)) == (ssize_t)strlen(text);
	close(fd);
	return ok;
}

int main(void)
{
	static const struct { const char *kind; int flag; } k[] = { { "net", CLONE_NEWNET }, { "uts", CLONE_NEWUTS } };
	int machine[2], first[2], second[2], e, s;
	for (int i = 0; i < 2; i++) machine[i] = file(k[i].kind);
	fflush(stdout);
	pid_t p = fork();
	if (!p) {
		if (setgid(1000) || setuid(1000) || prctl(PR_SET_DUMPABLE, 1)) _exit(9);
		CHECK(join(machine[0], CLONE_NEWNET) == EPERM, "a user joins the machine's");
		if (unshare(CLONE_NEWUSER)) _exit(9);
		CHECK(say("/proc/self/setgroups", "deny") && say("/proc/self/uid_map", "0 1000 1") && say("/proc/self/gid_map", "0 1000 1"), "its maps");
		for (int i = 0; i < 2; i++) {
			CHECK(!unshare(k[i].flag), "unshare: %s", strerror(errno));
			first[i] = file(k[i].kind);
			CHECK(!unshare(k[i].flag), "unshare: %s", strerror(errno));
			second[i] = file(k[i].kind);
			CHECK(!(e = join(first[i], k[i].flag)) && in(k[i].kind, first[i]), "%s: into its first: %d", k[i].kind, e);
			CHECK(!(e = join(second[i], 0)) && in(k[i].kind, second[i]), "%s: and back: %d", k[i].kind, e);
			CHECK((e = join(machine[i], k[i].flag)) == EPERM && in(k[i].kind, second[i]), "%s: the machine's: %d", k[i].kind, e);
			CHECK(!(s = apart(deeper, k[i].kind, k[i].flag, first[i], 0)), "%s: from a user namespace below: %x", k[i].kind, s);
			CHECK(!(s = apart(without, k[i].kind, k[i].flag, first[i], 0)), "%s: without CAP_SYS_ADMIN: %x", k[i].kind, s);
		}
		fflush(stdout);
		_exit(bad != 0);
	}
	waitpid(p, &s, 0);
	bad += s != 0;
	printf("%s test_setnsown\n", bad ? "FAIL" : "OK");
	return bad != 0;
}
