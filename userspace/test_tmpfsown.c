/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* tmpfs mode=, uid= and gid= set the root directory, as systemd-logind mounts
 * /run/user/UID ("mode=0700,uid=UID,gid=GID,size=..."); without them the root
 * is 1777 and owned by the mounter. Root. OK. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#define D "/tmp/tmpfsown"
int main(void)
{
	struct stat st;
	int bad = 0;
	mkdir(D, 0755);
	if (mount("tmpfs", D, "tmpfs", 0, "mode=0700,uid=1000,gid=1001,size=1m")) { printf("FAIL mount: %s\n", strerror(errno)); return 1; }
	if (stat(D, &st) || st.st_uid != 1000 || st.st_gid != 1001 || (st.st_mode & 07777) != 0700) {
		printf("FAIL the root is %u:%u %o, want 1000:1001 700\n", (unsigned)st.st_uid, (unsigned)st.st_gid, (unsigned)(st.st_mode & 07777)); bad = 1;
	}
	umount(D);
	if (mount("tmpfs", D, "tmpfs", 0, "size=1m")) { printf("FAIL mount (2): %s\n", strerror(errno)); return 1; }
	if (stat(D, &st) || st.st_uid != 0 || st.st_gid != 0 || (st.st_mode & 07777) != 01777) {
		printf("FAIL a plain mount's root is %u:%u %o, want 0:0 1777\n", (unsigned)st.st_uid, (unsigned)st.st_gid, (unsigned)(st.st_mode & 07777)); bad = 1;
	}
	umount(D);
	rmdir(D);
	puts(bad ? "FAILED" : "OK");
	return bad;
}
