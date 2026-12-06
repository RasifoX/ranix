// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* overlayfs layers named relative to the cwd, as LTP and many scripts give
 * them ("lowerdir=lower,upperdir=upper,workdir=work"): the mount works and
 * shows the lower layer's file, as Linux resolves the options from the
 * mounter's cwd. Ranix took only absolute paths and said EINVAL (LTP
 * execveat03, inotify07/08). Run as root. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void)
{
	char base[64];
	snprintf(base, sizeof base, "/tmp/ovlrel.%d", getpid());
	mkdir(base, 0755);
	if (mount("none", base, "tmpfs", 0, NULL)) { printf("FAIL tmpfs: %s\n", strerror(errno)); return 1; }
	if (chdir(base)) { puts("FAIL chdir"); return 1; }
	mkdir("lower", 0755); mkdir("upper", 0755); mkdir("work", 0755); mkdir("ovl", 0755);
	close(open("lower/seen", O_CREAT | O_WRONLY, 0644));
	int fails = 0;
	if (mount("overlay", "ovl", "overlay", 0, "lowerdir=lower,upperdir=upper,workdir=work")) {
		printf("FAIL overlay with relative layers: %s\n", strerror(errno));
		fails++;
	} else {
		struct stat st;
		if (stat("ovl/seen", &st)) { puts("FAIL the lower layer's file is not in the overlay"); fails++; }
		close(open("ovl/new", O_CREAT | O_WRONLY, 0644));
		if (stat("upper/new", &st)) { puts("FAIL a file made in the overlay did not land in the upper layer"); fails++; }
		umount("ovl");
	}
	chdir("/");
	umount(base);
	rmdir(base);
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
