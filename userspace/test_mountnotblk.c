// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* mount(2) of a block filesystem from a source that is not a usable block
 * device says why, as Linux's lookup_bdev: a character device (/dev/zero) is
 * ENOTBLK, a missing path ENOENT; an unknown filesystem type stays ENODEV.
 * LTP mounts /dev/zero to probe a type and read ENODEV as "not in this
 * kernel": ext2, ext4, vfat, exfat and ntfs tests were all skipped. Needs
 * CAP_SYS_ADMIN (run as root). OK. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

int main(void)
{
	const char *dir = "/tmp/mountnotblk";
	mkdir(dir, 0755);
	static const char *const fs[] = { "ext2", "ext4", "vfat" };
	for (unsigned i = 0; i < sizeof fs / sizeof fs[0]; i++) {
		if (mount("/dev/zero", dir, fs[i], 0, NULL) == 0) { umount(dir); FAIL("%s from /dev/zero mounted", fs[i]); }
		if (errno != ENOTBLK) FAIL("%s from /dev/zero: errno %d, want ENOTBLK", fs[i], errno);
		if (mount("/dev/no-such-disk", dir, fs[i], 0, NULL) == 0 || errno != ENOENT)
			FAIL("%s from a missing path: errno %d, want ENOENT", fs[i], errno);
	}
	if (mount("/dev/zero", dir, "nosuchfs", 0, NULL) == 0 || errno != ENODEV)
		FAIL("unknown type: errno %d, want ENODEV", errno);
	rmdir(dir);
	puts("OK");
	return 0;
}
