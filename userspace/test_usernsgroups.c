/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* setgroups(2) in a user namespace, as Linux: the groups are kernel gids, so a
 * gid the namespace does not map cannot be joined. Runs as root; the user part
 * drops to nobody.
 * - nobody in a new user namespace, no gid_map yet: setgroups is EPERM, and a
 *   root:root 0040 file stays closed to it;
 * - nobody may not write its own gid_map before "deny" in
 *   /proc/self/setgroups; after deny and the maps, setgroups is EPERM;
 * - a namespace root mapped (gid 0 inside = 65534 outside): setgroups of an
 *   unmapped gid is EINVAL; setgroups({0}) holds the outside gid 65534, which
 *   /proc/<pid>/status shows from outside, and getgroups gives back 0.
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define NOBODY 65534
#define SECRET "/tmp/usernsgroups.secret"

static int put(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY);
	if (fd < 0) return -errno;
	int r = write(fd, s, strlen(s)) == (ssize_t)strlen(s) ? 0 : -errno;
	close(fd);
	return r;
}

/* nobody's own namespace; prints its own FAIL lines, exits with their count */
static int unpriv(void)
{
	int fails = 0;
	gid_t g0 = 0;
	if (setgroups(0, NULL) || setgid(NOBODY) || setuid(NOBODY)) { puts("FAIL drop to nobody"); return 1; }
	prctl(PR_SET_DUMPABLE, 1, 0, 0, 0);
	if (unshare(CLONE_NEWUSER)) { printf("FAIL unshare %d\n", errno); return 1; }
	errno = 0;
	int r = setgroups(1, &g0);
	if (r != -1 || errno != EPERM) { printf("FAIL setgroups before gid_map: ret %d errno %d, want EPERM\n", r, errno); fails++; }
	int fd = open(SECRET, O_RDONLY);
	if (fd >= 0) { puts("FAIL root:root 0040 file readable after setgroups"); close(fd); fails++; }
	if (put("/proc/self/uid_map", "0 65534 1\n")) { puts("FAIL own uid_map"); return fails + 1; }
	if (put("/proc/self/gid_map", "0 65534 1\n") == 0) { puts("FAIL own gid_map taken before setgroups deny"); fails++; }
	else {
		if (put("/proc/self/setgroups", "deny")) { puts("FAIL setgroups deny"); return fails + 1; }
		if (put("/proc/self/gid_map", "0 65534 1\n")) { puts("FAIL own gid_map after deny"); return fails + 1; }
	}
	errno = 0;
	r = setgroups(1, &g0);
	if (r != -1 || errno != EPERM) { printf("FAIL setgroups after deny: ret %d errno %d\n", r, errno); fails++; }
	fd = open(SECRET, O_RDONLY);
	if (fd >= 0) { puts("FAIL root:root 0040 file readable at the end"); close(fd); fails++; }
	return fails;
}

int main(void)
{
	int fails = 0, st;
	setvbuf(stdout, NULL, _IONBF, 0);
	if (getuid() != 0) { puts("FAIL run as root"); return 1; }
	unlink(SECRET);
	int sfd = open(SECRET, O_CREAT | O_WRONLY | O_TRUNC, 0040);
	if (sfd < 0 || write(sfd, "s", 1) != 1) { puts("FAIL create secret"); return 1; }
	fchmod(sfd, 0040);
	fchown(sfd, 0, 0);
	close(sfd);

	pid_t c = fork();
	if (c == 0) _exit(unpriv());
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) fails++;

	/* a namespace whose maps root writes from outside */
	int go[2], done[2];
	if (pipe(go) || pipe(done)) { puts("FAIL pipe"); return 1; }
	c = fork();
	if (c == 0) {
		char x;
		close(go[1]); close(done[0]);
		if (unshare(CLONE_NEWUSER)) _exit(1);
		if (write(done[1], "u", 1) != 1 || read(go[0], &x, 1) != 1) _exit(1);
		gid_t g5 = 5, g0 = 0, back[4];
		errno = 0;
		int r = setgroups(1, &g5);
		if (r != -1 || errno != EINVAL) { printf("FAIL setgroups of an unmapped gid: ret %d errno %d, want EINVAL\n", r, errno); _exit(1); }
		if (setgroups(1, &g0)) { printf("FAIL setgroups of a mapped gid: errno %d\n", errno); _exit(1); }
		r = getgroups(4, back);
		if (r != 1 || back[0] != 0) { printf("FAIL getgroups inside: n %d first %d, want 1 and 0\n", r, r > 0 ? (int)back[0] : -1); _exit(1); }
		if (write(done[1], "s", 1) != 1 || read(go[0], &x, 1) != 1) _exit(1);
		_exit(0);
	}
	close(go[0]); close(done[1]);
	char x, p[64], buf[4096];
	if (read(done[0], &x, 1) != 1) { puts("FAIL child did not start"); return 1; }
	snprintf(p, sizeof p, "/proc/%d/uid_map", (int)c);
	if (put(p, "0 65534 1\n")) { puts("FAIL root wrote no uid_map"); fails++; }
	snprintf(p, sizeof p, "/proc/%d/gid_map", (int)c);
	if (put(p, "0 65534 1\n")) { puts("FAIL root wrote no gid_map"); fails++; }
	if (write(go[1], "g", 1) != 1) { puts("FAIL go"); return 1; }
	if (read(done[0], &x, 1) == 1) {
		snprintf(p, sizeof p, "/proc/%d/status", (int)c);
		int fd = open(p, O_RDONLY), n = fd >= 0 ? read(fd, buf, sizeof buf - 1) : -1;
		if (fd >= 0) close(fd);
		buf[n > 0 ? n : 0] = 0;
		char *gl = strstr(buf, "\nGroups:");
		if (!gl) { puts("FAIL no Groups line"); fails++; }
		else {
			gl += 8;
			while (*gl == ' ' || *gl == '\t') gl++;
			if (strncmp(gl, "65534", 5)) { printf("FAIL Groups outside: '%.12s', want 65534\n", gl); fails++; }
		}
		if (write(go[1], "e", 1) != 1) { }
	}
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) fails++;
	unlink(SECRET);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
