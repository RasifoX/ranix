// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* After pivot_root the mount table lists what the new root can reach, not the
 * old root's mounts under their old names. Fjord's rootsw pivots from the
 * initramfs to the disk and mounts /proc, /dev and /sys again: Casper's and the
 * Nitro's /proc/mounts then showed /proc three times and /dev, /sys twice, so a
 * df or findmnt saw mounts nobody could reach. A child pivots into a directory
 * with its own proc: /proc appears once, and every listed mountpoint exists
 * from there. Needs root. OK. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sched.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define BASE "/tmp/pivotmounts"

int main(void)
{
	if (geteuid() != 0) { puts("OK (not root)"); return 0; }
	mkdir(BASE, 0755);
	mkdir(BASE "/proc", 0555);
	mkdir(BASE "/oldroot", 0755);
	pid_t c = fork();
	if (c == 0) {
		setvbuf(stdout, NULL, _IONBF, 0);
		/* what Linux asks first (a private namespace, new_root a mount point);
		 * Ranix needs neither */
		(void)unshare(CLONE_NEWNS);
		(void)mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
		(void)mount(BASE, BASE, NULL, MS_BIND, NULL);
		if (syscall(SYS_pivot_root, BASE, BASE "/oldroot") != 0) { puts("FAIL pivot_root"); _exit(1); }
		if (chdir("/") != 0) _exit(1);
		if (mount("none", "/proc", "proc", 0, NULL) != 0) { puts("FAIL mount proc"); _exit(1); }
		FILE *f = fopen("/proc/mounts", "r");
		if (!f) { puts("FAIL /proc/mounts"); _exit(1); }
		char l[512], dev[128], mp[256], fs[64];
		int procs = 0, bad = 0;
		while (fgets(l, sizeof l, f)) {
			if (sscanf(l, "%127s %255s %63s", dev, mp, fs) != 3) continue;
			if (!strcmp(mp, "/proc")) procs++;
			struct stat st;
			if (stat(mp, &st) != 0) { printf("listed but not there: %s", l); bad++; }
		}
		fclose(f);
		umount("/proc");
		if (procs != 1 || bad) { printf("FAIL /proc listed %d times, %d unreachable\n", procs, bad); _exit(1); }
		puts("OK");
		_exit(0);
	}
	int st = 1;
	waitpid(c, &st, 0);
	rmdir(BASE "/proc"); rmdir(BASE "/oldroot"); rmdir(BASE);
	return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}
