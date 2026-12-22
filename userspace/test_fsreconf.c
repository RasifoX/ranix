/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* fsconfig's phases, as Linux's fs_context: a context fspick made takes
 * parameters for the reconfigure (systemd sets "noswap" on a mounted tmpfs
 * so; Ranix said EBUSY), and CMD_RECONFIGURE then applies them (here: ro,
 * read back through statvfs). A context fsopen made and CMD_CREATE built
 * takes no more filesystem parameters until fsmount: EBUSY. Runs in a mount
 * namespace of its own. Prints OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>

#ifndef SYS_fsopen
#define SYS_fsopen 430
#define SYS_fsconfig 431
#define SYS_fspick 433
#endif
#define CMD_SET_FLAG 0
#define CMD_SET_STRING 1
#define CMD_CREATE 6
#define CMD_RECONFIGURE 7

static int bad;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: "); printf(__VA_ARGS__); printf(" (errno %d)\n", errno); bad++; } } while (0)

static long cfg(int fd, int cmd, const char *k, const char *v)
{
	return syscall(SYS_fsconfig, fd, cmd, k, v, 0);
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL)) {
		printf("FAIL: own mount namespace (errno %d)\nFAIL\n", errno);
		return 1;
	}
	const char *dir = "/tmp/qw-fsreconf";
	mkdir(dir, 0755);
	CHECK(mount("tmpfs", dir, "tmpfs", 0, "size=4m") == 0, "mount tmpfs");

	int fd = (int)syscall(SYS_fspick, AT_FDCWD, dir, 0);
	CHECK(fd >= 0, "fspick");
	CHECK(cfg(fd, CMD_SET_STRING, "size", "8m") == 0, "reconfigure parameter size=8m");
	CHECK(cfg(fd, CMD_SET_STRING, "mode", "0755") == 0, "reconfigure parameter mode=0755");
	CHECK(cfg(fd, CMD_SET_FLAG, "ro", NULL) == 0, "reconfigure flag ro");
	CHECK(cfg(fd, CMD_RECONFIGURE, NULL, NULL) == 0, "CMD_RECONFIGURE");
	struct statvfs sv;
	CHECK(statvfs(dir, &sv) == 0 && (sv.f_flag & ST_RDONLY), "read-only after the reconfigure");
	CHECK(cfg(fd, CMD_SET_FLAG, "rw", NULL) == 0, "a second round: rw");
	CHECK(cfg(fd, CMD_RECONFIGURE, NULL, NULL) == 0, "second CMD_RECONFIGURE");
	CHECK(statvfs(dir, &sv) == 0 && !(sv.f_flag & ST_RDONLY), "writable again");
	close(fd);

	fd = (int)syscall(SYS_fsopen, "tmpfs", 0);
	CHECK(fd >= 0, "fsopen tmpfs");
	CHECK(cfg(fd, CMD_SET_STRING, "size", "1m") == 0, "creation parameter");
	CHECK(cfg(fd, CMD_CREATE, NULL, NULL) == 0, "CMD_CREATE");
	errno = 0;
	CHECK(cfg(fd, CMD_SET_STRING, "size", "2m") == -1 && errno == EBUSY, "parameter after CMD_CREATE: EBUSY");
	close(fd);

	umount(dir);
	rmdir(dir);
	printf(bad ? "FAIL\n" : "OK\n");
	return bad != 0;
}
