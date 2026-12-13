/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * A mountinfo watch sees changes to its own mount namespace only, as Linux's
 * mounts_poll (ns->event): a child that mounts and unmounts in a namespace of
 * its own must not wake the parent's poll, and the parent's own mount must.
 * systemd's PID 1 watches mountinfo this way; with one count for every
 * namespace, each sandboxed service it started woke it, and it re-read the
 * table without end. Root. Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int changed(int fd)
{
	struct pollfd p = { .fd = fd, .events = POLLPRI };
	return poll(&p, 1, 0) == 1 && (p.revents & POLLPRI);
}

int main(void)
{
	int bad = 0;
	mkdir("/tmp/mnev", 0755);
	int fd = open("/proc/self/mountinfo", O_RDONLY);
	if (fd < 0) { printf("FAIL open mountinfo\nFAIL\n"); return 1; }
	changed(fd);   /* start from now */
	if (changed(fd)) { printf("FAIL a second poll with no change reports one\n"); bad = 1; }
	pid_t c = fork();
	if (c == 0) {
		if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL)) _exit(2);
		for (int i = 0; i < 20; i++) {
			if (mount("tmpfs", "/tmp/mnev", "tmpfs", 0, NULL)) _exit(3);
			umount("/tmp/mnev");
		}
		_exit(0);
	}
	int st = 0;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { printf("FAIL child status 0x%x\n", st); bad = 1; }
	if (changed(fd)) { printf("FAIL mounts in another namespace woke this one's watch\n"); bad = 1; }
	if (mount("tmpfs", "/tmp/mnev", "tmpfs", 0, NULL)) { printf("FAIL own mount\n"); bad = 1; }
	else {
		if (!changed(fd)) { printf("FAIL own namespace's mount not seen\n"); bad = 1; }
		umount("/tmp/mnev");
	}
	rmdir("/tmp/mnev");
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
