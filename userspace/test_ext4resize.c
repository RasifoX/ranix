/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* EXT4_IOC_RESIZE_FS asking for the size the filesystem has is done at once: what
 * systemd-growfs asks at every first boot of an image. test_ext4resize [DIR]
 * (/mnt). First failure or OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <unistd.h>

#define RESIZE_FS _IOW('f', 16, uint64_t)
#define CHECK(c) do { if (!(c)) { printf("FAIL %d %s (errno=%d)\n", __LINE__, #c, errno); return 1; } } while (0)

/* the superblock's count: statfs leaves the metadata out */
static uint64_t blocks(const char *dir)
{
	char d[128], m[128], t[32], dev[128] = "";
	uint8_t sb[1024];
	FILE *f = fopen("/proc/mounts", "r");
	while (f && fscanf(f, "%127s %127s %31s %*s %*d %*d", d, m, t) == 3)
		if (!strcmp(m, dir)) strcpy(dev, d);
	if (f) fclose(f);
	int fd = open(dev, O_RDONLY);
	ssize_t n = pread(fd, sb, sizeof sb, 1024);
	close(fd);
	uint32_t lo;
	memcpy(&lo, sb + 4, 4);
	return n == sizeof sb ? lo : 0;
}

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/mnt";
	struct statfs s;
	if (statfs(dir, &s) || s.f_type != 0xEF53) { puts("SKIP: no ext4 there"); return 0; }
	int fd = open(dir, O_RDONLY | O_DIRECTORY);
	uint64_t n = blocks(dir), less = n - 1;
	CHECK(fd >= 0 && n > 1);
	CHECK(ioctl(fd, RESIZE_FS, &n) == 0);
	CHECK(ioctl(fd, RESIZE_FS, &less) == -1 && errno == EINVAL);
	CHECK(ioctl(fd, RESIZE_FS, (void *)8) == -1 && errno == EFAULT);
	pid_t p = fork();
	if (!p) {
		if (setresuid(65534, 65534, 65534)) _exit(2);
		_exit(!(ioctl(fd, RESIZE_FS, &n) == -1 && errno == EPERM));
	}
	int st = -1;
	CHECK(waitpid(p, &st, 0) == p && st == 0);
	close(fd);
	CHECK(blocks(dir) == n);
	puts("OK");
	return 0;
}
