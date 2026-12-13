/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * A sysfs attribute can be watched with epoll, as on Linux: systemd-logind
 * adds /sys/class/tty/tty0/active for EPOLLPRI and would not start when that
 * failed. Once read, nothing has changed, so no POLLPRI comes; poll() says
 * readable.
 * FAIL lines, then OK or FAIL. */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <unistd.h>

int main(void)
{
	int bad = 0;
	int fd = open("/sys/class/tty/tty0/active", O_RDONLY | O_NOCTTY | O_CLOEXEC);
	if (fd < 0) { printf("FAIL open tty0/active: %s\nFAIL\n", strerror(errno)); return 1; }
	int ep = epoll_create1(EPOLL_CLOEXEC);
	struct epoll_event ev = { .events = EPOLLPRI };
	if (epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev)) { printf("FAIL epoll_ctl: %s\n", strerror(errno)); bad = 1; }
	else {
		/* Linux reports POLLPRI|POLLERR until the file is read once; after
		 * that, only a change does (logind reads it on every wakeup) */
		char buf[32];
		if (epoll_wait(ep, &ev, 1, 100) != 1 || !(ev.events & EPOLLPRI)) { printf("FAIL no POLLPRI before the first read\n"); bad = 1; }
		if (pread(fd, buf, sizeof buf, 0) <= 0) { printf("FAIL read\n"); bad = 1; }
		if (epoll_wait(ep, &ev, 1, 100) != 0) { printf("FAIL POLLPRI after a read, without a change\n"); bad = 1; }
	}
	struct pollfd p = { .fd = fd, .events = POLLIN };
	if (poll(&p, 1, 0) != 1 || !(p.revents & POLLIN)) { printf("FAIL poll not readable 0x%x\n", p.revents); bad = 1; }
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
