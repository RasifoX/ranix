/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * /proc/sys files can be watched with epoll, as Linux's proc_sys_poll:
 * /proc/sys/kernel/hostname gives POLLPRI once after sethostname, not before;
 * any /proc file is pollable, readable at once (Linux 5.15 measured: /proc/meminfo
 * too, through proc_reg_poll). systemd-journald
 * watches hostname this way and would not start without it. Root; in a UTS
 * namespace of its own. FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/wait.h>
#include <unistd.h>

static int child(void)
{
	int bad = 0;
	if (unshare(CLONE_NEWUTS)) { printf("FAIL unshare: %s\n", strerror(errno)); return 1; }
	int h = open("/proc/sys/kernel/hostname", O_RDONLY | O_CLOEXEC);
	int ep = epoll_create1(EPOLL_CLOEXEC);
	struct epoll_event ev = { .events = EPOLLPRI };
	if (h < 0 || epoll_ctl(ep, EPOLL_CTL_ADD, h, &ev)) { printf("FAIL watch hostname: %s\n", strerror(errno)); return 1; }
	if (epoll_wait(ep, &ev, 1, 50) != 0) { printf("FAIL POLLPRI before a change\n"); bad = 1; }
	if (sethostname("procsyspoll", 11)) { printf("FAIL sethostname: %s\n", strerror(errno)); bad = 1; }
	if (epoll_wait(ep, &ev, 1, 500) != 1 || !(ev.events & EPOLLPRI)) { printf("FAIL no POLLPRI after sethostname\n"); bad = 1; }
	if (epoll_wait(ep, &ev, 1, 50) != 0) { printf("FAIL POLLPRI again without a change\n"); bad = 1; }
	int m = open("/proc/meminfo", O_RDONLY | O_CLOEXEC);
	struct epoll_event mi = { .events = EPOLLIN };
	int ep2 = epoll_create1(EPOLL_CLOEXEC);
	if (m < 0 || epoll_ctl(ep2, EPOLL_CTL_ADD, m, &mi)) { printf("FAIL /proc/meminfo not watchable: %s\n", strerror(errno)); bad = 1; }
	else if (epoll_wait(ep2, &mi, 1, 50) != 1) { printf("FAIL /proc/meminfo not readable by poll\n"); bad = 1; }
	return bad;
}

int main(void)
{
	pid_t p = fork();
	if (p == 0) { int r = child(); fflush(stdout); _exit(r); }
	int st = 0;
	waitpid(p, &st, 0);
	int ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
	printf(ok ? "OK\n" : "FAIL\n");
	return !ok;
}
