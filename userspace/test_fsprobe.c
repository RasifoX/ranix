/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Probing for a filesystem, as tools do: mount(2) of a type the kernel does
 * not have is ENODEV on Linux, whatever else is wrong (LTP's
 * tst_fs_is_supported). Ranix said EINVAL, so LTP took xfs, btrfs and
 * bcachefs for present and tried them. And ext3, which the ext2 driver mounts
 * journal and all, is listed in /proc/filesystems. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>

int main(void)
{
	int fails = 0;
	mkdir("/tmp/fsprobe", 0755);
	const char *none[] = { "nosuchfs", "xfs", "btrfs", "bcachefs" };
	for (unsigned i = 0; i < sizeof none / sizeof none[0]; i++) {
		errno = 0;
		int r = mount("/dev/null", "/tmp/fsprobe", none[i], 0, NULL);
		if (r == 0 || errno != ENODEV) {
			printf("FAIL mount -t %s: %s, want ENODEV\n", none[i], r == 0 ? "mounted" : strerror(errno));
			fails++;
			if (r == 0) umount("/tmp/fsprobe");
		}
	}
	FILE *f = fopen("/proc/filesystems", "r");
	char line[64];
	int ext3 = 0;
	while (f && fgets(line, sizeof line, f)) if (!strcmp(line, "\text3\n")) ext3 = 1;
	if (f) fclose(f);
	if (!ext3) { printf("FAIL ext3 not in /proc/filesystems\n"); fails++; }
	if (!fails) printf("OK\n");
	return fails != 0;
}
