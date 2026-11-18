/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What /proc/self/fd/N names for a file with no path, as Linux names it:
 *   a socket   socket:[ino]     the ino fstat gives
 *   a pipe     pipe:[ino]       each pipe its own, both ends the same
 *   eventfd    anon_inode:[eventfd]     epoll  anon_inode:[eventpoll]
 *   timerfd    anon_inode:[timerfd]     signalfd anon_inode:[signalfd]
 *   inotify    anon_inode:inotify
 * lsof, ss -p, systemd and debuggers sort fds by these names. Prints OK or
 * FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <unistd.h>

static int failed;

static void link_of(int fd, char *out, size_t n)
{
	char p[64];
	snprintf(p, sizeof p, "/proc/self/fd/%d", fd);
	ssize_t r = readlink(p, out, n - 1);
	out[r < 0 ? 0 : r] = '\0';
}

static void expect(const char *what, int fd, const char *want)
{
	char got[128];
	link_of(fd, got, sizeof got);
	if (strcmp(got, want)) { printf("FAIL: %s: '%s', want '%s'\n", what, got, want); failed = 1; }
}

/* kind:[ino] with the ino fstat reports */
static void expect_ino(const char *what, int fd, const char *kind)
{
	struct stat st;
	char want[64];
	if (fstat(fd, &st)) { printf("FAIL: %s: fstat errno=%d\n", what, errno); failed = 1; return; }
	if (!st.st_ino) { printf("FAIL: %s: st_ino 0\n", what); failed = 1; }
	snprintf(want, sizeof want, "%s:[%llu]", kind, (unsigned long long)st.st_ino);
	expect(what, fd, want);
}

int main(void)
{
	int s = socket(AF_INET, SOCK_STREAM, 0);
	expect_ino("tcp socket", s, "socket");
	int sv[2];
	socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
	expect_ino("unix socket", sv[0], "socket");

	int p[2], q[2];
	if (pipe(p) || pipe(q)) { printf("FAIL: pipe\n"); return 1; }
	expect_ino("pipe read end", p[0], "pipe");
	expect_ino("pipe write end", p[1], "pipe");
	struct stat a, b, c;
	fstat(p[0], &a); fstat(p[1], &b); fstat(q[0], &c);
	if (a.st_ino != b.st_ino) { printf("FAIL: a pipe's two ends differ in st_ino\n"); failed = 1; }
	if (a.st_ino == c.st_ino) { printf("FAIL: two pipes share st_ino %llu\n", (unsigned long long)a.st_ino); failed = 1; }

	expect("eventfd", eventfd(0, 0), "anon_inode:[eventfd]");
	expect("epoll", epoll_create1(0), "anon_inode:[eventpoll]");
	expect("timerfd", timerfd_create(CLOCK_MONOTONIC, 0), "anon_inode:[timerfd]");
	sigset_t m;
	sigemptyset(&m);
	sigaddset(&m, SIGUSR1);
	expect("signalfd", signalfd(-1, &m, 0), "anon_inode:[signalfd]");
	expect("inotify", inotify_init1(0), "anon_inode:inotify");

	printf(failed ? "FAIL\n" : "OK\n");
	return failed;
}
