/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* mount -t devpts: what chroots, containers and init scripts run to get a
 * /dev/pts of their own. It failed with ENODEV (no such filesystem type), so a
 * chroot had no terminals (CPython's os.openpty: ENOENT). The mount must show
 * the pty slave a new /dev/ptmx gets, as the same device, and carry data to the
 * master. Root only. Prints OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void)
{
	const char *dir = "/tmp/test_devpts";
	mkdir(dir, 0755);
	if (mount("devpts", dir, "devpts", 0, "gid=5,mode=620,ptmxmode=666") != 0) {
		printf("FAIL mount: %s\n", strerror(errno));
		return 1;
	}
	int m = posix_openpt(O_RDWR | O_NOCTTY);
	if (m < 0 || grantpt(m) || unlockpt(m)) { printf("FAIL ptmx: %s\n", strerror(errno)); return 1; }
	const char *name = ptsname(m);
	if (!name || strncmp(name, "/dev/pts/", 9)) { printf("FAIL ptsname %s\n", name ? name : "(null)"); return 1; }
	char path[64];
	snprintf(path, sizeof path, "%s/%s", dir, name + 9);
	struct stat a, b;
	const char *bad = NULL;
	if (stat(name, &a) || stat(path, &b)) bad = "slave not in the mount";
	else if (!S_ISCHR(b.st_mode) || a.st_rdev != b.st_rdev) bad = "not the same device";
	int s = bad ? -1 : open(path, O_RDWR | O_NOCTTY);
	if (!bad && s < 0) bad = "slave would not open";
	if (!bad) {
		char buf[16] = {0};
		if (write(s, "hi\n", 3) != 3) bad = "write to slave";
		else if (read(m, buf, sizeof buf - 1) < 2 || strncmp(buf, "hi", 2)) bad = "master did not get it";
	}
	if (s >= 0) close(s);
	close(m);
	if (umount(dir) != 0 && !bad) bad = "umount";
	rmdir(dir);
	if (bad) { printf("FAIL %s\n", bad); return 1; }
	puts("OK");
	return 0;
}
