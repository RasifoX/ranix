/* SPDX-License-Identifier: EUPL-1.2 */
/* user.max_user_namespaces: it bounds what is made below, whoever makes it there, and is
 * given back when a namespace ends; who may write it. bubblewrap's --disable-userns stands on it. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/syscall.h>
#include <unistd.h>
#define F "/proc/sys/user/max_user_namespaces"

static int bad;
#define T(x, ...) do { if (!(x)) { printf("FAIL: line %d errno %d: ", __LINE__, errno); printf(__VA_ARGS__); puts(""); bad = 1; } } while (0)
static int put(const char *path, const char *s) { int f = open(path, O_WRONLY); if (f < 0) return -errno; int r = (int)write(f, s, strlen(s)); r = r < 0 ? -errno : 0; close(f); return r; }
static long now(void) { char b[32] = ""; int f = open(F, O_RDONLY); if (f < 0 || read(f, b, 31) <= 0) return -1; close(f); return atol(b); }
static int below(void) { errno = 0; return unshare(CLONE_NEWUSER) ? -errno : 0; }
static int in_child(int (*fn)(void)) { fflush(stdout); pid_t p = fork(); if (!p) { int r = fn(); fflush(stdout); _exit(r < 0 ? -r : r); } int st; waitpid(p, &st, 0); return WIFEXITED(st) ? WEXITSTATUS(st) : -1; }
static int in_clone(void) { fflush(stdout); pid_t p = fork(); if (!p) { pid_t q = (pid_t)syscall(SYS_clone, CLONE_NEWUSER | 17, 0, 0, 0, 0); if (!q) _exit(0); if (q < 0) _exit(errno); waitpid(q, NULL, 0); _exit(0); } int st; waitpid(p, &st, 0); return WEXITSTATUS(st); }

static int limited(void)
{
	struct stat st;
	if (setgid(1000) || setuid(1000) || prctl(PR_SET_DUMPABLE, 1)) return 1;   /* else /proc/self is root's */
	T(put(F, "5") == -EACCES, "a user without rights wrote it");
	if (below()) { T(0, "no namespace to begin with"); return bad; }
	T(put("/proc/self/uid_map", "0 1000 1") == 0 && put("/proc/self/setgroups", "deny") == 0 && put("/proc/self/gid_map", "0 1000 1") == 0, "its ids");
	T(now() == 2147483647, "a new one begins at %ld", now());
	T(!stat(F, &st) && (st.st_mode & 0777) == 0644, "mode %o", st.st_mode);
	T(put(F, "-1") == -EINVAL && put(F, "x") == -EINVAL && put(F, "2147483648") == -EINVAL, "not a number for it");
	T(put(F, "0") == 0 && in_child(below) == ENOSPC, "none allowed");
#ifdef __x86_64__
	T(in_clone() == ENOSPC, "none allowed, by clone");
#endif
	T(put(F, "1\n") == 0 && now() == 1, "one allowed");
	for (int i = 0; i < 20; i++) T(in_child(below) == 0, "given back, round %d", i);
	/* one that lives takes the place; its end gives it back */
	int p[2], q[2]; char c;
	if (pipe(p) || pipe(q)) return 1;
	pid_t k = fork();
	if (!k) { int r = below(); write(p[1], r ? "n" : "y", 1); read(q[0], &c, 1); _exit(0); }
	T(read(p[0], &c, 1) == 1 && c == 'y', "the first of two");
	T(in_child(below) == ENOSPC, "the second of two");
	write(q[1], "x", 1); waitpid(k, NULL, 0);
	T(in_child(below) == 0, "after the first ended");
	/* as bubblewrap: into the one allowed, and there nothing written opens the way again */
	T(below() == 0, "into it");
	T(put("/proc/self/uid_map", "0 0 1") == 0 && put("/proc/self/gid_map", "0 0 1") == 0, "its ids below");
	T(in_child(below) == ENOSPC, "a level further");
	T(put(F, "1000") == 0 && now() == 1000, "its own limit is its own");
	T(in_child(below) == ENOSPC, "raised below, still bounded above");
	return bad;
}

int main(void)
{
	long first = now();
	T(first > 0, "the first namespace: %ld", first);
	bad |= in_child(limited);
	T(now() == first, "outside it is %ld, was %ld", now(), first);
	puts(bad ? "NOT OK" : "OK");
	return bad;
}
