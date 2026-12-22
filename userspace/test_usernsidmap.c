/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What a uid_map write must be, as Linux map_write. Runs as root, writing a
 * child's map from outside.
 * - malformed or overlapping lines are EINVAL: two inside ranges that
 *   overlap, two outside ranges that overlap, a count of 0, a range that
 *   wraps, a line that is not three numbers;
 * - a good map is taken once; a second write is EPERM;
 * - in a nested namespace each outside range must be mapped whole in the
 *   parent namespace, and written from there: a task further out may not
 *   (EPERM otherwise);
 * - two writers racing on one map: exactly one wins;
 * - user namespaces nest 33 deep below the first (ENOSPC beyond).
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;

static int put(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY);
	if (fd < 0) return -errno;
	int r = write(fd, s, strlen(s)) == (ssize_t)strlen(s) ? 0 : -errno;
	close(fd);
	return r;
}

static void expect(const char *path, const char *map, int want, const char *what)
{
	int r = put(path, map);
	if (r != want) { printf("FAIL %s: got %d, want %d\n", what, r, want); fails++; }
}

/* a child in a new user namespace, waiting on go; nested: it makes a second
 * one below the first after the parent maps the first */
static pid_t target(int nested, int *go_w, int *ready_r)
{
	int go[2], ready[2];
	if (pipe(go) || pipe(ready)) return -1;
	pid_t c = fork();
	if (c == 0) {
		char x;
		close(go[1]); close(ready[0]);
		if (unshare(CLONE_NEWUSER)) _exit(1);
		if (write(ready[1], "u", 1) != 1) _exit(1);
		if (nested) {
			if (read(go[0], &x, 1) != 1) _exit(1);   /* the first is mapped */
			if (unshare(CLONE_NEWUSER)) _exit(1);
			if (write(ready[1], "n", 1) != 1) _exit(1);
		}
		if (read(go[0], &x, 1) < 0) _exit(1);
		_exit(0);
	}
	close(go[0]); close(ready[1]);
	char x;
	if (read(ready[0], &x, 1) != 1) { close(go[1]); close(ready[0]); waitpid(c, NULL, 0); return -1; }
	*go_w = go[1];
	*ready_r = ready[0];
	return c;
}

static void finish(pid_t c, int go_w, int ready_r)
{
	close(go_w);
	close(ready_r);
	waitpid(c, NULL, 0);
}

static void ranges(void)
{
	int go, ready;
	char p[64];
	pid_t c = target(0, &go, &ready);
	if (c < 0) { puts("FAIL target"); fails++; return; }
	snprintf(p, sizeof p, "/proc/%d/uid_map", (int)c);
	expect(p, "0 100000 10\n5 200000 10\n", -EINVAL, "inside ranges overlap");
	expect(p, "0 100000 10\n20 100005 10\n", -EINVAL, "outside ranges overlap");
	expect(p, "0 100000 0\n", -EINVAL, "count 0");
	expect(p, "4294967290 100000 10\n", -EINVAL, "inside range wraps");
	expect(p, "0 4294967290 10\n", -EINVAL, "outside range wraps");
	expect(p, "0 100000\n", -EINVAL, "two numbers");
	expect(p, "0 x 10\n", -EINVAL, "not a number");
	expect(p, "0 100000 10 7\n", -EINVAL, "four numbers");
	expect(p, "0 100000 10\n20 300000 5\n", 0, "a good map");
	expect(p, "0 100000 10\n", -EPERM, "a second write");
	char b[128];
	int fd = open(p, O_RDONLY), n = fd >= 0 ? read(fd, b, sizeof b - 1) : -1;
	if (fd >= 0) close(fd);
	b[n > 0 ? n : 0] = 0;
	unsigned v[6] = { 0 };
	if (sscanf(b, "%u %u %u %u %u %u", v, v + 1, v + 2, v + 3, v + 4, v + 5) != 6 ||
	    v[0] != 0 || v[1] != 100000 || v[2] != 10 || v[3] != 20 || v[4] != 300000 || v[5] != 5) { printf("FAIL uid_map reads '%s'\n", b); fails++; }
	finish(c, go, ready);
}

static void nested_maps(const char *p);

static void nested(void)
{
	int go, ready;
	char p[64], x;
	pid_t c = target(1, &go, &ready);
	if (c < 0) { puts("FAIL nested target"); fails++; return; }
	snprintf(p, sizeof p, "/proc/%d/gid_map", (int)c);
	expect(p, "0 0 10\n", 0, "the first namespace's gids");
	snprintf(p, sizeof p, "/proc/%d/uid_map", (int)c);
	expect(p, "0 0 10\n", 0, "the first namespace's map");
	snprintf(p, sizeof p, "/proc/%d/ns/user", (int)c);
	int first = open(p, O_RDONLY);
	snprintf(p, sizeof p, "/proc/%d/uid_map", (int)c);
	if (write(go, "m", 1) != 1 || read(ready, &x, 1) != 1) { puts("FAIL nested sync"); fails++; finish(c, go, ready); return; }
	/* the task is now in the second namespace: its map's outside ids are the first's */
	expect(p, "0 0 10\n", -EPERM, "nested map from two namespaces out");
	pid_t w = fork();
	if (w == 0) {
		fails = 0;
		if (setns(first, CLONE_NEWUSER)) { puts("FAIL setns"); _exit(1); }
		nested_maps(p);
		_exit(fails != 0);
	}
	int st;
	close(first);
	waitpid(w, &st, 0);
	if (st) fails++;
	finish(c, go, ready);
}

/* from the first namespace, the second one's parent */
static void nested_maps(const char *p)
{
	expect(p, "0 5 10\n", -EPERM, "nested range past the parent's map");
	expect(p, "0 20 1\n", -EPERM, "nested id the parent does not map");
	expect(p, "0 0 10\n", 0, "nested range inside the parent's map");
}

static void race(void)
{
	int bad = 0;
	for (int round = 0; round < 50; round++) {
		int go, ready, start[2];
		char p[64];
		pid_t c = target(0, &go, &ready);
		if (c < 0 || pipe(start)) { puts("FAIL race target"); fails++; return; }
		snprintf(p, sizeof p, "/proc/%d/uid_map", (int)c);
		pid_t w[2];
		for (int i = 0; i < 2; i++) {
			w[i] = fork();
			if (w[i] == 0) {
				char y;
				close(start[1]);
				int fd = open(p, O_WRONLY);
				if (read(start[0], &y, 1) < 0) _exit(2);
				const char *m = i ? "0 200000 10\n" : "0 100000 10\n";
				_exit(fd >= 0 && write(fd, m, strlen(m)) == (ssize_t)strlen(m) ? 0 : 1);
			}
		}
		close(start[0]);
		close(start[1]);   /* both start together */
		int won = 0, st;
		for (int i = 0; i < 2; i++) {
			waitpid(w[i], &st, 0);
			if (WIFEXITED(st) && WEXITSTATUS(st) == 0) won++;
		}
		if (won != 1) bad++;
		finish(c, go, ready);
	}
	if (bad) { printf("FAIL two racing uid_map writers: %d of 50 rounds without exactly one winner\n", bad); fails++; }
}

static int depth(void)
{
	for (int i = 1; i <= 40; i++) {
		if (unshare(CLONE_NEWUSER)) {
			if (i == 34 && errno == ENOSPC) return 0;
			printf("FAIL nesting stopped at %d with errno %d, want 34 and ENOSPC\n", i, errno);
			return 1;
		}
		if (put("/proc/self/setgroups", "deny") || put("/proc/self/gid_map", "0 0 1\n") || put("/proc/self/uid_map", "0 0 1\n")) { printf("FAIL uid_map at level %d\n", i); return 1; }
	}
	puts("FAIL 40 nested user namespaces, want ENOSPC at the 34th");
	return 1;
}

int main(void)
{
	int st;
	setvbuf(stdout, NULL, _IONBF, 0);
	if (getuid() != 0) { puts("FAIL run as root"); return 1; }
	ranges();
	nested();
	race();
	pid_t c = fork();
	if (c == 0) _exit(depth());
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) fails++;
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
