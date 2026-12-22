/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Synthetic text files of any length, as Linux's seq_file: cgroup.procs of a
 * cgroup with 400 processes lists all of them, read whole or a few bytes at a
 * time; /proc/self/cgroup names a cgroup 24 levels deep with long names in
 * full. Ranix cut cgroup.procs at a 96-byte buffer (about ten pids) and the
 * /proc path at 160 bytes and 16 levels. Works below the cgroup the test runs
 * in (a delegated scope on a systemd host), on a cgroup2 mount of its own.
 * Prints OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>

#define NPROC 400
#define DEPTH 24

static int bad;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: "); printf(__VA_ARGS__); printf(" (errno %d)\n", errno); bad++; } } while (0)

static char mnt[] = "/tmp/qw-cgtext";
static char base[4096];   /* the test's own cgroup on that mount */

static int put(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY);
	if (fd < 0) return -1;
	int r = write(fd, text, strlen(text)) == (ssize_t)strlen(text) ? 0 : -1;
	close(fd);
	return r;
}

/* the whole file, read chunk bytes at a time; its length */
static int slurp(const char *path, char *out, int cap, int chunk)
{
	int fd = open(path, O_RDONLY), n = 0;
	if (fd < 0) return -1;
	for (;;) {
		int want = chunk < cap - 1 - n ? chunk : cap - 1 - n;
		if (want <= 0) break;
		ssize_t r = read(fd, out + n, (size_t)want);
		if (r <= 0) break;
		n += (int)r;
	}
	close(fd);
	out[n] = 0;
	return n;
}

static void move_self(const char *cg)
{
	char p[4200], me[16];
	snprintf(p, sizeof p, "%s/cgroup.procs", cg);
	snprintf(me, sizeof me, "%d", getpid());
	CHECK(put(p, me) == 0, "move self to %.60s...", cg);
}

static void many_procs(void)
{
	char cg[4200], procs[4300];
	snprintf(cg, sizeof cg, "%s/qw-many", base);
	CHECK(mkdir(cg, 0755) == 0 || errno == EEXIST, "mkdir %s", cg);
	snprintf(procs, sizeof procs, "%s/cgroup.procs", cg);
	int gate[2];
	if (pipe(gate)) { printf("FAIL: pipe\n"); bad++; return; }
	pid_t kids[NPROC];
	int made = 0;
	for (int i = 0; i < NPROC; i++) {
		pid_t p = fork();
		if (p == 0) { char c; close(gate[1]); read(gate[0], &c, 1); _exit(0); }
		if (p < 0) break;
		kids[made++] = p;
		char t[16];
		snprintf(t, sizeof t, "%d", p);
		if (put(procs, t)) { printf("FAIL: move pid %d (errno %d)\n", p, errno); bad++; break; }
	}
	CHECK(made == NPROC, "forked %d of %d", made, NPROC);

	static char whole[65536], bytes[65536];
	int n1 = slurp(procs, whole, sizeof whole, 65536);
	int n2 = slurp(procs, bytes, sizeof bytes, 7);
	int lines = 0;
	for (int i = 0; i < n1; i++) lines += whole[i] == '\n';
	CHECK(lines == made, "cgroup.procs lists %d of %d (%d bytes)", lines, made, n1);
	CHECK(n1 == n2 && !memcmp(whole, bytes, (size_t)n1), "7-byte reads give the same text (%d vs %d bytes)", n2, n1);
	int found = 0;
	for (int i = 0; i < made; i++) {
		char t[16];
		snprintf(t, sizeof t, "\n%d\n", kids[i]);
		if (strstr(whole, t + 1) == whole || strstr(whole, t)) found++;
	}
	CHECK(found == made, "every child listed (%d of %d)", found, made);

	close(gate[1]);
	for (int i = 0; i < made; i++) waitpid(kids[i], NULL, 0);
	close(gate[0]);
	CHECK(rmdir(cg) == 0, "rmdir %s", cg);
}

static void deep_path(const char *own)
{
	char cg[4200], want[4200], name[64];
	memset(name, 'n', 60);
	name[60] = 0;
	snprintf(cg, sizeof cg, "%s", base);
	snprintf(want, sizeof want, "0::%s", own);
	if (!strcmp(own, "/")) want[3] = 0;
	for (int d = 0; d < DEPTH; d++) {
		name[0] = (char)('a' + d);
		size_t l = strlen(cg);
		snprintf(cg + l, sizeof cg - l, "/%s", name);
		l = strlen(want);
		snprintf(want + l, sizeof want - l, "/%s", name);
		if (mkdir(cg, 0755) && errno != EEXIST) { printf("FAIL: mkdir depth %d (errno %d)\n", d, errno); bad++; return; }
	}
	strcat(want, "\n");
	move_self(cg);
	char got[8192];
	int n = slurp("/proc/self/cgroup", got, sizeof got, 4096);
	CHECK(n == (int)strlen(want) && !strcmp(got, want), "/proc/self/cgroup %d bytes, want %d", n, (int)strlen(want));
	char few[8192];
	slurp("/proc/self/cgroup", few, sizeof few, 5);
	CHECK(!strcmp(few, want), "/proc/self/cgroup read 5 bytes at a time");
	move_self(base);
	for (int d = DEPTH; d > 0; d--) {
		CHECK(rmdir(cg) == 0, "rmdir depth %d", d);
		*strrchr(cg, '/') = 0;
	}
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	/* first: Linux gives /proc/self/cgroup no "0::" line before cgroup2 is mounted somewhere */
	mkdir(mnt, 0755);
	if (mount("none", mnt, "cgroup2", 0, NULL)) { printf("FAIL: mount cgroup2 (errno %d)\n", errno); return 1; }
	char own[4096];
	int n = slurp("/proc/self/cgroup", own, sizeof own, 4096);
	char *p = strstr(own, "0::");
	if (n <= 0 || !p) { printf("FAIL: /proc/self/cgroup\n"); return 1; }
	memmove(own, p + 3, strlen(p + 3) + 1);
	if ((p = strchr(own, '\n'))) *p = 0;
	snprintf(base, sizeof base, "%s%s", mnt, strcmp(own, "/") ? own : "");
	many_procs();
	deep_path(own);
	umount(mnt);
	rmdir(mnt);
	printf(bad ? "FAIL\n" : "OK\n");
	return bad != 0;
}
