/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The errors Linux gives where LTP's syscall suite found Ranix giving others
 * (each checked against Linux 6.1's answer in LTP):
 *   link(dir) EPERM (linkat01; was EISDIR)
 *   open(dir or a link to one, O_RDONLY|O_CREAT) EISDIR (open11; succeeded)
 *   mq_unlink of a name past NAME_MAX ENAMETOOLONG (mq_unlink01; ENOENT)
 *   clock_nanosleep(CLOCK_THREAD_CPUTIME_ID) EOPNOTSUPP (clock_nanosleep01; EINVAL)
 *   on a read-only mount, for root: access(W_OK) EROFS (access04; succeeded),
 *   lchown of a link EROFS (lchown02; EPERM), and rmdir of a directory with a
 *   filesystem mounted on it EBUSY (rmdir02; EROFS)
 * Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include "new_sysnr.h"

static int fails;
#define WANT(call, err, what) do { errno = 0; long _r = (long)(call); \
	if (_r != -1 || errno != (err)) { printf("FAIL %s: %ld %s, want %s\n", what, _r, strerror(errno), strerror(err)); fails++; } } while (0)

int main(void)
{
	mkdir("/tmp/en", 0755);
	mkdir("/tmp/en/d", 0755);
	symlink("/tmp/en/d", "/tmp/en/dl");
	WANT(link("/tmp/en/d", "/tmp/en/d2"), EPERM, "link(dir)");
	WANT(open("/tmp/en/d", O_RDONLY | O_CREAT, 0644), EISDIR, "open(dir, O_CREAT)");
	WANT(open("/tmp/en/dl", O_RDONLY | O_CREAT, 0644), EISDIR, "open(link to dir, O_CREAT)");
	char longname[300] = "/";
	memset(longname + 1, 'q', 280); longname[281] = 0;
	WANT(mq_unlink(longname), ENAMETOOLONG, "mq_unlink(long)");
	/* the system call itself: musl's wrapper answers EINVAL for this clock
	 * without asking the kernel; LTP calls the kernel */
	struct timespec ts = { 0, 1000 };
	WANT(syscall(SYS_clock_nanosleep, CLOCK_THREAD_CPUTIME_ID, 0, &ts, NULL), EOPNOTSUPP, "clock_nanosleep(THREAD_CPUTIME)");

	/* a read-only mount, root asking */
	mkdir("/tmp/en/ro", 0755);
	if (mount("tmpfs", "/tmp/en/ro", "tmpfs", 0, NULL) == 0) {
		mkdir("/tmp/en/ro/sub", 0755);
		mkdir("/tmp/en/ro/mp", 0755);
		symlink("sub", "/tmp/en/ro/ln");
		if (mount("tmpfs", "/tmp/en/ro", "tmpfs", MS_REMOUNT | MS_RDONLY, NULL) == 0) {
			WANT(access("/tmp/en/ro/sub", W_OK), EROFS, "access(W_OK) on a read-only mount");
			WANT(lchown("/tmp/en/ro/ln", 1, 1), EROFS, "lchown on a read-only mount");
		} else { printf("FAIL remount read-only: %s\n", strerror(errno)); fails++; }
		umount("/tmp/en/ro");
	} else { printf("FAIL mount tmpfs: %s\n", strerror(errno)); fails++; }
	mkdir("/tmp/en/mp", 0755);
	if (mount("tmpfs", "/tmp/en/mp", "tmpfs", MS_RDONLY, NULL) == 0) {
		WANT(rmdir("/tmp/en/mp"), EBUSY, "rmdir of a mount point (read-only mounted)");
		umount("/tmp/en/mp");
	}
	rmdir("/tmp/en/mp"); rmdir("/tmp/en/ro"); unlink("/tmp/en/dl"); rmdir("/tmp/en/d"); rmdir("/tmp/en");
	if (!fails) printf("OK\n");
	return fails != 0;
}
