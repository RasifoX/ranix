/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* chown and chmod of a /dev node stay, as on Linux's devtmpfs: udev gives
 * input, video and kvm nodes the groups of the distribution's /etc/group.
 * Root; /dev/full is changed and put back. OK. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void)
{
	struct stat a, b;
	int bad = 0;
	if (stat("/dev/full", &a)) { printf("FAIL stat: %s\n", strerror(errno)); return 1; }
	if (chown("/dev/full", 7, 44) || chmod("/dev/full", 0640)) { printf("FAIL chown/chmod: %s\n", strerror(errno)); return 1; }
	if (stat("/dev/full", &b) || b.st_uid != 7 || b.st_gid != 44 || (b.st_mode & 07777) != 0640 || !S_ISCHR(b.st_mode))
		{ printf("FAIL /dev/full is %u:%u %o after chown 7:44 and chmod 640\n", (unsigned)b.st_uid, (unsigned)b.st_gid, (unsigned)b.st_mode); bad = 1; }
	if (chown("/dev/full", a.st_uid, a.st_gid) || chmod("/dev/full", a.st_mode & 07777)) { printf("FAIL putting it back: %s\n", strerror(errno)); bad = 1; }
	puts(bad ? "FAILED" : "OK");
	return bad;
}
