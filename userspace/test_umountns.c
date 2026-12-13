/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * A bind mount copied into a new mount namespace is unmounted there like any
 * other: a file bound onto a file (systemd's transient /etc/machine-id) and a
 * directory bound onto a directory both umount2(..., 0) to 0 in a child that
 * did unshare(CLONE_NEWNS), while the parent's copies stay mounted and are
 * unmounted after. systemd-machine-id-commit does exactly this to write the
 * machine id under its bind mount; on Ranix it said EBUSY and the unit failed
 * on every first boot. Measured the same on Linux 5.15. Root.
 * FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define D "/tmp/umountns"
static int bad;

static int same(const char *a, const char *b)   /* the bind shows its source */
{
	struct stat x, y;
	return !stat(a, &x) && !stat(b, &y) && x.st_ino == y.st_ino && x.st_dev == y.st_dev;
}

int main(void)
{
	mkdir(D, 0755);
	if (mount("t", D, "tmpfs", 0, NULL)) { printf("FAIL tmpfs: %s\nFAIL\n", strerror(errno)); return 1; }
	close(open(D "/src", O_CREAT | O_WRONLY, 0644));
	close(open(D "/dst", O_CREAT | O_WRONLY, 0644));
	mkdir(D "/sd", 0755); mkdir(D "/dd", 0755);
	if (mount(D "/src", D "/dst", NULL, MS_BIND, NULL) || mount(D "/sd", D "/dd", NULL, MS_BIND, NULL)) {
		printf("FAIL bind: %s\nFAIL\n", strerror(errno)); umount2(D, MNT_DETACH); return 1;
	}
	pid_t c = fork();
	if (c == 0) {
		int e = 0;
		if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_SLAVE | MS_REC, NULL)) _exit(10);
		if (umount2(D "/dst", 0)) { printf("FAIL child: umount of a file bind: %s\n", strerror(errno)); e = 1; }
		if (umount2(D "/dd", 0)) { printf("FAIL child: umount of a directory bind: %s\n", strerror(errno)); e = 1; }
		if (!e && (same(D "/src", D "/dst") || same(D "/sd", D "/dd"))) { printf("FAIL child: still bound after umount\n"); e = 1; }
		_exit(e);
	}
	int st = 0;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { if (WEXITSTATUS(st) == 10) printf("FAIL unshare\n"); bad = 1; }
	if (!same(D "/src", D "/dst") || !same(D "/sd", D "/dd")) { printf("FAIL the parent's binds went with the child's\n"); bad = 1; }
	if (umount2(D "/dst", 0)) { printf("FAIL parent: umount file bind: %s\n", strerror(errno)); bad = 1; }
	if (umount2(D "/dd", 0)) { printf("FAIL parent: umount directory bind: %s\n", strerror(errno)); bad = 1; }
	if (umount2(D, 0)) { printf("FAIL umount tmpfs: %s\n", strerror(errno)); bad = 1; umount2(D, MNT_DETACH); }
	rmdir(D);
	printf("%s\n", bad ? "FAIL" : "OK");
	return bad;
}
