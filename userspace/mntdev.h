/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The disk under a mounted directory, for the tests that work below the file
 * system. Its name is not fixed: the suite's ext4 is a partition of a SATA
 * disk, a single-test run may give a whole one; the mount table knows. */
#ifndef MNTDEV_H
#define MNTDEV_H

#include <fcntl.h>
#include <mntent.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/statvfs.h>
#include <unistd.h>

/* the device node dir is mounted from; -1 when that is no disk */
static inline int mnt_dev(const char *dir, char *dev, size_t n)
{
	FILE *f = setmntent("/proc/self/mounts", "r");
	struct mntent *m;
	int r = -1;
	if (!f) return -1;
	while ((m = getmntent(f)))              /* the last one listed is on top */
		if (!strcmp(m->mnt_dir, dir)) {
			r = strncmp(m->mnt_fsname, "/dev/", 5) ? -1 : 0;
			snprintf(dev, n, "%s", m->mnt_fsname);
		}
	endmntent(f);
	return r;
}

/* Ranix keeps an unknown disk read-only until it is named: dev, the ext4 at
 * dir, is the test's own, named here by its first identity line and mounted
 * again. 0 when dir can be written, -1 when it stays read-only. */
static inline int mnt_make_rw(const char *dir, const char *dev)
{
	struct statvfs sv;
	if (statvfs(dir, &sv) || !(sv.f_flag & ST_RDONLY)) return 0;
	char idp[128], id[128] = {0};
	snprintf(idp, sizeof idp, "/sys/class/block/%s/id", dev + 5);
	int f = open(idp, O_RDONLY), d = open(dev, O_RDONLY);
	if (f >= 0 && read(f, id, sizeof id - 1) > 0) id[strcspn(id, "\n")] = 0;
	if (f >= 0) close(f);
	int r = d < 0 || !id[0] || ioctl(d, 0x12F0 /* BLKRANIXALLOW */, id) || umount(dir) || mount(dev, dir, "ext4", 0, NULL);
	if (d >= 0) close(d);
	return r ? -1 : 0;
}

#endif
