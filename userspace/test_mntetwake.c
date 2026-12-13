/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * Edge-triggered epoll on /proc/self/mountinfo, as libmount's monitor (and so
 * systemd's PID 1) watches it: one event for a mount in this namespace, none
 * for mounts in another one, as Linux 5.15 measures (IN|PRI|ET: first=1,
 * other-ns=0, own=1; PRI|ET: 0, 0, 1). Root. FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <sys/epoll.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int count(int ep)
{
	struct epoll_event e[4];
	int n = 0, r;
	for (int k = 0; k < 50 && (r = epoll_wait(ep, e, 4, 50)) > 0; k++) n += r;
	return n;
}

int main(void)
{
	int bad = 0;
	mkdir("/tmp/etw", 0755);
	unsigned modes[2] = { EPOLLIN | EPOLLPRI | EPOLLET, EPOLLPRI | EPOLLET };
	const char *nm[2] = { "IN|PRI|ET", "PRI|ET" };
	for (int m = 0; m < 2; m++) {
		int fd = open("/proc/self/mountinfo", O_RDONLY);
		int ep = epoll_create1(0);
		struct epoll_event ev = { .events = modes[m] };
		epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
		int first = count(ep);
		pid_t c = fork();
		if (c == 0) {
			if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL)) _exit(2);
			for (int i = 0; i < 10; i++) { mount("tmpfs", "/tmp/etw", "tmpfs", 0, NULL); umount("/tmp/etw"); }
			_exit(0);
		}
		waitpid(c, NULL, 0);
		int other = count(ep);
		mount("tmpfs", "/tmp/etw", "tmpfs", 0, NULL);
		int own = count(ep);
		umount("/tmp/etw");
		count(ep);
		if (first > 1) { printf("FAIL %s: %d events at the start, want at most 1\n", nm[m], first); bad = 1; }
		if (other) { printf("FAIL %s: %d events for another namespace's mounts, want 0\n", nm[m], other); bad = 1; }
		if (own < 1 || own > 2) { printf("FAIL %s: %d events for an own mount, want 1\n", nm[m], own); bad = 1; }
		close(ep);
		close(fd);
	}
	rmdir("/tmp/etw");
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
