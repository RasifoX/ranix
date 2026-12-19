/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A socket bound to a path is a file: a process in another network namespace
 * that sees the file connects to it, as Linux's unix_find_bsd (systemd's
 * PrivateNetwork=yes services reach the D-Bus system socket so). An abstract
 * name stays in its namespace. Root. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void)
{
	struct sockaddr_un p = { .sun_family = AF_UNIX }, a = { .sun_family = AF_UNIX };
	snprintf(p.sun_path, sizeof p.sun_path, "/tmp/unixnetns.%d", (int)getpid());
	snprintf(a.sun_path + 1, sizeof a.sun_path - 1, "unixnetns.%d", (int)getpid());
	socklen_t alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + strlen(a.sun_path + 1));
	int ps = socket(AF_UNIX, SOCK_STREAM, 0), as = socket(AF_UNIX, SOCK_STREAM, 0);
	if (bind(ps, (void *)&p, sizeof p) || listen(ps, 4) || bind(as, (void *)&a, alen) || listen(as, 4)) { printf("FAIL bind: %s\n", strerror(errno)); return 1; }
	pid_t c = fork();
	if (!c) {
		if (unshare(CLONE_NEWNET)) { printf("FAIL unshare: %s\n", strerror(errno)); _exit(1); }
		int bad = 0, s1 = socket(AF_UNIX, SOCK_STREAM, 0), s2 = socket(AF_UNIX, SOCK_STREAM, 0);
		if (connect(s1, (void *)&p, sizeof p)) { printf("FAIL a path from another network namespace: %s, Linux connects\n", strerror(errno)); bad = 1; }
		if (!connect(s2, (void *)&a, alen)) { printf("FAIL an abstract name reached from another network namespace\n"); bad = 1; }
		_exit(bad);
	}
	int st = 0;
	waitpid(c, &st, 0);
	unlink(p.sun_path);
	int bad = !WIFEXITED(st) || WEXITSTATUS(st);
	puts(bad ? "FAILED" : "OK");
	return bad;
}
