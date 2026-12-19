/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Root of a new user namespace drops capabilities from its bounding set and
 * sets its securebits, CAP_SETPCAP being checked in that namespace as Linux's
 * ns_capable: systemd does both for every PrivateUsers=yes unit. Root. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

static void put(const char *f, const char *v) { int fd = open(f, O_WRONLY); if (fd >= 0) { if (write(fd, v, strlen(v)) < 0) {} close(fd); } }

int main(void)
{
	pid_t c = fork();
	if (!c) {
		if (unshare(CLONE_NEWUSER)) { printf("FAIL unshare: %s\n", strerror(errno)); _exit(1); }
		put("/proc/self/setgroups", "deny");
		put("/proc/self/uid_map", "0 0 1");
		put("/proc/self/gid_map", "0 0 1");
		int bad = 0;
		if (prctl(PR_CAPBSET_DROP, 10, 0, 0, 0)) { printf("FAIL PR_CAPBSET_DROP in a user namespace: %s, Linux 0\n", strerror(errno)); bad = 1; }
		else if (prctl(PR_CAPBSET_READ, 10, 0, 0, 0) != 0) { printf("FAIL capability 10 still in the bounding set\n"); bad = 1; }
		if (prctl(PR_SET_SECUREBITS, 1 << 2 /* SECBIT_NO_SETUID_FIXUP */, 0, 0, 0)) { printf("FAIL PR_SET_SECUREBITS in a user namespace: %s, Linux 0\n", strerror(errno)); bad = 1; }
		_exit(bad);
	}
	int st = 0;
	waitpid(c, &st, 0);
	int bad = !WIFEXITED(st) || WEXITSTATUS(st);
	puts(bad ? "FAILED" : "OK");
	return bad;
}
