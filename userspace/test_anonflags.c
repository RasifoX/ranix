// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* Anonymous-inode fds: F_GETFL and fdinfo flags must match Linux. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>

static int bad;

static int fdinfo_flags(int fd, unsigned long *out)
{
	char path[64], buf[512];
	snprintf(path, sizeof path, "/proc/self/fdinfo/%d", fd);
	int f = open(path, O_RDONLY);
	if (f < 0) return -1;
	ssize_t n = read(f, buf, sizeof buf - 1);
	close(f);
	if (n <= 0) return -1;
	buf[n] = 0;
	char *p = strstr(buf, "flags:");
	if (!p) return -1;
	*out = strtoul(p + 6, NULL, 8);
	return 0;
}

static void check(const char *name, int fd, int nonblock, int cloexec)
{
	/* Linux: inotify is O_RDONLY, the other anon fds O_RDWR */
	int acc = strcmp(name, "inotify") ? O_RDWR : O_RDONLY;
	if (fd < 0) { printf("FAIL %s: create\n", name); bad = 1; return; }
	int gl = fcntl(fd, F_GETFL);
	if ((gl & O_ACCMODE) != acc) { printf("FAIL %s: accmode %o\n", name, gl); bad = 1; }
	if (!!(gl & O_NONBLOCK) != nonblock) { printf("FAIL %s: F_GETFL nonblock %o\n", name, gl); bad = 1; }
	if (gl & O_CLOEXEC) { printf("FAIL %s: F_GETFL has O_CLOEXEC\n", name); bad = 1; }
	unsigned long fl;
	if (fdinfo_flags(fd, &fl)) { printf("FAIL %s: fdinfo\n", name); bad = 1; return; }
	if ((fl & O_ACCMODE) != (unsigned long)acc) { printf("FAIL %s: fdinfo accmode %lo\n", name, fl); bad = 1; }
	if (!!(fl & O_NONBLOCK) != nonblock) { printf("FAIL %s: fdinfo nonblock %lo\n", name, fl); bad = 1; }
	if (!!(fl & O_CLOEXEC) != cloexec) { printf("FAIL %s: fdinfo cloexec %lo\n", name, fl); bad = 1; }
	close(fd);
}

int main(void)
{
	sigset_t m;
	sigemptyset(&m);
	sigaddset(&m, SIGUSR1);

	check("eventfd", eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK), 1, 1);
	check("timerfd", timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC), 0, 1);
	check("signalfd", signalfd(-1, &m, SFD_NONBLOCK), 1, 0);
	check("epoll", epoll_create1(EPOLL_CLOEXEC), 0, 1);
	check("inotify", inotify_init1(0), 0, 0);
	if (bad) return 1;
	printf("OK\n");
	return 0;
}
