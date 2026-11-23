/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /dev/shm as on Linux: a directory (mode 1777) with a tmpfs on it, so that a
 * chroot or container that mounts its own devtmpfs finds an empty /dev/shm and
 * mounts its own tmpfs there. It was a symlink to /run/shm: in a chroot the
 * link pointed at a /run/shm that was not there (sem_open: ENOENT, CPython's
 * ProcessPool), and a tmpfs mounted "on" it went to the host's /run/shm.
 * Checks: /dev/shm is a 1777 directory on tmpfs; a fresh devtmpfs has an empty
 * shm directory; a tmpfs mounted there stays out of the host's /dev/shm;
 * /run/shm still reaches /dev/shm. Root only. Prints OK. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

#define TMPFS_MAGIC 0x01021994

int main(void)
{
	struct stat st;
	struct statfs fs;
	if (lstat("/dev/shm", &st) || !S_ISDIR(st.st_mode)) { puts("FAIL /dev/shm is not a directory"); return 1; }
	if ((st.st_mode & 07777) != 01777) { printf("FAIL /dev/shm mode %o\n", st.st_mode & 07777); return 1; }
	if (statfs("/dev/shm", &fs) || fs.f_type != TMPFS_MAGIC) { puts("FAIL no tmpfs on /dev/shm"); return 1; }

	const char *d = "/tmp/test_devshm";
	mkdir(d, 0755);
	if (mount("dev", d, "devtmpfs", 0, NULL)) { printf("FAIL devtmpfs: %s\n", strerror(errno)); return 1; }
	char shm[64]; snprintf(shm, sizeof shm, "%s/shm", d);
	const char *bad = NULL;
	if (lstat(shm, &st) || !S_ISDIR(st.st_mode)) bad = "fresh devtmpfs: shm not a directory";
	else if (mount("shm", shm, "tmpfs", 0, NULL)) bad = "tmpfs on the chroot's shm refused";
	else {
		char f[96]; snprintf(f, sizeof f, "%s/only-here", shm);
		int fd = open(f, O_CREAT | O_WRONLY, 0600);
		if (fd < 0) bad = "file in the chroot's shm";
		else {
			close(fd);
			if (access("/dev/shm/only-here", F_OK) == 0) bad = "the chroot's tmpfs reached the host's /dev/shm";
			unlink(f);
		}
		umount(shm);
	}
	umount(d);
	rmdir(d);
	if (bad) { printf("FAIL %s\n", bad); return 1; }

	int fd = open("/run/shm/test_devshm", O_CREAT | O_WRONLY, 0600);
	if (fd < 0 || access("/dev/shm/test_devshm", F_OK)) { puts("FAIL /run/shm does not reach /dev/shm"); return 1; }
	close(fd);
	unlink("/dev/shm/test_devshm");
	puts("OK");
	return 0;
}
