/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* In a pid namespace with a /proc of its own, stat and status say pid, parent, group and
 * session as that namespace numbers them, as ps there needs. Prints OK or FAIL. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL: " __VA_ARGS__); printf("\n"); fflush(stdout); _exit(1); } while (0)

static long status_nr(const char *text, const char *key)
{
	const char *s = strstr(text, key);
	return s ? atol(s + strlen(key)) : -1;
}

static void look(int pid, int ppid, int pgrp, int sid)
{
	char path[64], b[4096];
	int nr, pp, pg, ss;
	char st;
	snprintf(path, sizeof path, "/proc/%d/stat", pid);
	int fd = open(path, O_RDONLY);
	int n = fd < 0 ? -1 : (int)read(fd, b, sizeof b - 1);
	if (n <= 0) FAIL("no %s", path);
	close(fd);
	b[n] = 0;
	char *end = strrchr(b, ')');
	nr = atoi(b);
	if (!end || sscanf(end + 1, " %c %d %d %d", &st, &pp, &pg, &ss) != 4) FAIL("stat reads '%s'", b);
	if (nr != pid || pp != ppid || pg != pgrp || ss != sid)
		FAIL("stat of %d: %d parent %d group %d session %d, want parent %d group %d session %d", pid, nr, pp, pg, ss, ppid, pgrp, sid);
	snprintf(path, sizeof path, "/proc/%d/status", pid);
	fd = open(path, O_RDONLY);
	n = fd < 0 ? -1 : (int)read(fd, b, sizeof b - 1);
	if (n <= 0) FAIL("no %s", path);
	close(fd);
	b[n] = 0;
	if (status_nr(b, "\nTgid:") != pid || status_nr(b, "\nPid:") != pid || status_nr(b, "\nPPid:") != ppid ||
	    status_nr(b, "\nTracerPid:") != 0)
		FAIL("status of %d: Tgid %ld Pid %ld PPid %ld", pid, status_nr(b, "\nTgid:"), status_nr(b, "\nPid:"), status_nr(b, "\nPPid:"));
}

static int inside(void)
{
	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL)) { /* an initramfs root may refuse */ }
	if (mount("proc", "/proc", "proc", 0, NULL)) FAIL("mount /proc");
	look(1, 0, 0, 0);
	int go[2], st;
	char c;
	if (pipe(go)) FAIL("pipe");
	pid_t k = fork();
	if (!k) {
		if (setsid() != getpid()) _exit(1);
		if (write(go[1], "x", 1) != 1) _exit(1);
		pause();
	}
	if (read(go[0], &c, 1) != 1) FAIL("child");
	look(k, 1, k, k);
	kill(k, 9);
	waitpid(k, &st, 0);
	return 0;
}

int main(void)
{
	int st;
	if (unshare(CLONE_NEWPID | CLONE_NEWNS)) { printf("FAIL: unshare\n"); return 1; }
	pid_t c = fork();
	if (!c) _exit(inside());
	if (waitpid(c, &st, 0) != c || st) { printf("FAIL: status %x\n", st); return 1; }
	printf("OK\n");
	return 0;
}
