/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A user namespace's maps written from outside it, by the rules of
 * user_namespaces(7): bubblewrap and rootless container tools make the child
 * first and map it from the parent. The creator needs no capability for one
 * line with its own id (the gid only after "deny" in setgroups); a range or
 * another's id takes CAP_SETUID or CAP_SETGID in the parent namespace, uid 0 of
 * the parent also CAP_SETFCAP; another user, and a namespace further out than
 * the parent, may not write at all. Prints OK, or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define USER 1000
#define OTHER 2000
#define SETGID 6
#define SETUID 7
#define SETFCAP 31

static int bad;

static void put(const char *what, int pid, const char *file, const char *s, int want)
{
	char path[48];
	snprintf(path, sizeof path, "/proc/%d/%s", pid, file);
	int fd = open(path, O_WRONLY), e = 0;
	if (fd < 0 || write(fd, s, strlen(s)) != (ssize_t)strlen(s)) e = errno;
	if (fd >= 0) close(fd);
	/* a file of another user's is refused at the open */
	if (e == want || (want == EPERM && e == EACCES)) return;
	printf("FAIL %s, %s \"%s\": %s, want %s\n", what, file, s, strerror(e), strerror(want));
	bad = 1;
}

static int go;   /* closed, it lets the last target go on and exit */

/* a child in a new user namespace that waits, then exits with its uid */
static pid_t target(void)
{
	int p[2];
	if (pipe(p)) exit(2);
	fflush(stdout);
	pid_t c = syscall(SYS_clone, SIGCHLD | CLONE_NEWUSER, 0, 0, 0, 0);
	if (c < 0) { perror("FAIL clone"); exit(1); }
	if (!c) {
		char x;
		close(p[1]);
		if (read(p[0], &x, 1) < 0) _exit(1);
		_exit(getuid() == getgid() ? (int)getuid() & 127 : 126);
	}
	close(p[0]);
	go = p[1];
	return c;
}

static void done(const char *what, pid_t c, int want)
{
	int st;
	close(go);
	waitpid(c, &st, 0);
	if (want >= 0 && st != want << 8) { printf("FAIL %s: the child is %x, want uid %d\n", what, st, want); bad = 1; }
}

static void drop(unsigned id, const uint32_t *keep, int n)
{
	struct { uint32_t version; int pid; } h = { 0x20080522, 0 };
	struct { uint32_t eff, perm, inh; } c[2] = { { 0, 0, 0 }, { 0, 0, 0 } };
	for (int i = 0; i < n; i++) c[0].eff |= 1u << keep[i];
	c[0].perm = c[0].eff;
	prctl(PR_SET_KEEPCAPS, 1);
	if (setresgid(id, id, id) || setresuid(id, id, id) || syscall(SYS_capset, &h, c)) { perror("FAIL drop"); exit(1); }
	prctl(PR_SET_DUMPABLE, 1);   /* /proc/self is this user's again */
}

static void creator(void)
{
	drop(USER, NULL, 0);
	const char *w = "the creator";
	pid_t c = target();
	put(w, c, "uid_map", "0 1000 2", EPERM);
	put(w, c, "uid_map", "0 2000 1", EPERM);
	put(w, c, "uid_map", "0 0 1", EPERM);
	put(w, c, "uid_map", "0 1000 1\n5 1001 1", EPERM);
	put(w, c, "gid_map", "5 1000 1", EPERM);   /* before "deny" */
	put(w, c, "setgroups", "deny", 0);
	put(w, c, "gid_map", "5 2000 1", EPERM);
	put(w, c, "gid_map", "5 1000 1", 0);
	put(w, c, "uid_map", "5 1000 1", 0);
	put(w, c, "uid_map", "5 1000 1", EPERM);   /* once */
	done(w, c, 5);

	/* the grandchild's parent namespace is not this one */
	int p[2], q[2], st;
	pid_t g;
	char x;
	if (pipe(p) || pipe(q)) exit(2);
	fflush(stdout);
	c = fork();
	if (!c) {
		if (unshare(CLONE_NEWUSER)) _exit(1);
		put("inside", getpid(), "setgroups", "deny", 0);
		put("inside", getpid(), "gid_map", "0 1000 1", 0);
		put("inside", getpid(), "uid_map", "0 1000 1", 0);
		g = target();
		if (write(p[1], &g, sizeof g) != sizeof g || read(q[0], &x, 1) != 1) _exit(1);
		put("its own child", g, "uid_map", "0 0 1", 0);
		done("grandchild", g, -1);
		_exit(bad);
	}
	if (read(p[0], &g, sizeof g) != sizeof g) exit(1);
	put("from two out", g, "uid_map", "0 1000 1", EPERM);
	if (write(q[1], "x", 1) != 1) exit(1);
	waitpid(c, &st, 0);
	if (st) { printf("FAIL the nested one: %x\n", st); bad = 1; }
}

static void able(void)
{
	static const uint32_t set[] = { SETUID, SETGID };
	drop(USER, set, 2);
	const char *w = "with CAP_SETUID and CAP_SETGID";
	pid_t c = target();
	put(w, c, "uid_map", "0 0 1", EPERM);   /* the parent's root takes CAP_SETFCAP too */
	put(w, c, "uid_map", "0 5000 100", 0);
	put(w, c, "gid_map", "0 5000 100", 0);   /* no "deny" needed */
	done(w, c, -1);
}

static void able_fcap(void)
{
	static const uint32_t set[] = { SETUID, SETGID, SETFCAP };
	drop(USER, set, 3);
	pid_t c = target();
	put("and CAP_SETFCAP", c, "uid_map", "0 0 1", 0);
	done("", c, -1);
}

static void run(void (*fn)(void))
{
	int st;
	fflush(stdout);
	pid_t c = fork();
	if (!c) { bad = 0; fn(); fflush(stdout); _exit(bad); }
	waitpid(c, &st, 0);
	if (st) bad = 1;
}

static int victim;
static void stranger(void)
{
	static const uint32_t set[] = { SETUID, SETGID };
	drop(OTHER, set, 0);
	put("another user", victim, "setgroups", "deny", EPERM);
	put("another user", victim, "uid_map", "0 2000 1", EPERM);
	put("another user", victim, "uid_map", "0 1000 1", EPERM);
}

int main(void)
{
	if (getuid()) { printf("SKIP: needs root\n"); return 0; }
	run(creator);
	run(able);
	run(able_fcap);
	victim = target();
	run(stranger);
	put("root", victim, "uid_map", "0 0 10\n10 3000 5", 0);
	put("root", victim, "gid_map", "0 0 10", 0);
	done("root", victim, 0);
	printf("%s\n", bad ? "FAIL" : "OK");
	return bad;
}
