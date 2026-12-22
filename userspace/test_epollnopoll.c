// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* epoll refuses a file with no poll method (EPERM), as Linux's file_can_poll:
 * a task's own /proc files, a filesystem context (fsopen, fspick), a Landlock
 * ruleset, secret memory (LTP epoll_ctl06); poll finds the same files ready.
 * /proc/self/mounts and the files outside /proc/<pid> can be watched. Root. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <sys/epoll.h>
#include <sys/syscall.h>
#include <unistd.h>

static int bad;

static void look(const char *what, int fd, int want)
{
	if (fd < 0) { if (errno != ENOSYS && errno != EOPNOTSUPP) { printf("FAIL %s: open errno %d\n", what, errno); bad = 1; } return; }
	int e = epoll_create1(0);
	struct epoll_event ev = { .events = EPOLLIN };
	errno = 0;
	int r = epoll_ctl(e, EPOLL_CTL_ADD, fd, &ev);
	if (want ? (r != -1 || errno != want) : r != 0) { printf("FAIL %s: %d errno %d, want errno %d\n", what, r, errno, want); bad = 1; }
	struct pollfd p = { fd, POLLIN, 0 };
	if (poll(&p, 1, 0) != 1 || !(p.revents & POLLIN)) { printf("FAIL %s: poll says %x\n", what, p.revents); bad = 1; }
	close(e);
	close(fd);
}

int main(void)
{
	look("/proc/self/maps", open("/proc/self/maps", O_RDONLY), EPERM);
	look("/proc/self/status", open("/proc/self/status", O_RDONLY), EPERM);
	look("/proc/self/mounts", open("/proc/self/mounts", O_RDONLY), 0);
	look("/proc/meminfo", open("/proc/meminfo", O_RDONLY), 0);
	look("fsopen", (int)syscall(430, "tmpfs", 0), EPERM);
	look("fspick", (int)syscall(433, AT_FDCWD, "/proc", 0), EPERM);
	unsigned long long attr[1] = { 1 };
	look("landlock ruleset", (int)syscall(444, attr, sizeof attr, 0), EPERM);
	look("memfd_secret", (int)syscall(447, 0), EPERM);
	puts(bad ? "FAIL" : "OK");
	return bad;
}
