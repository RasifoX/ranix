/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A SATA disk is /dev/sda, as Linux names it, and in sysfs too: udev's
 * persistent-storage rules match sd* only, and without them there is no
 * /dev/disk/by-uuid, so an fstab line UUID=... for the EFI partition sends
 * Debian to emergency mode. Needs an AHCI disk. OK. */
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void)
{
	struct stat st;
	if (stat("/dev/sda", &st) || !S_ISBLK(st.st_mode)) { puts("FAIL no block device /dev/sda"); return 1; }
	if (access("/sys/class/block/sda", F_OK)) { puts("FAIL no /sys/class/block/sda"); return 1; }
	if (!access("/dev/sata0", F_OK)) { puts("FAIL the disk still has its old name too"); return 1; }
	puts("OK");
	return 0;
}
