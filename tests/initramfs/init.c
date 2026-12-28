/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /init of tests/initramfsboot.sh: every name in /manifest (tests/initramfs/make.py)
 * must be there with its kind, mode, owner, links, time, size and data. */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

static int fails, names;
#define T(c, ...) do { if (!(c)) { printf("INITRAMFS FAIL: %s: ", path); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

static uint64_t fnv(const char *path)
{
	static unsigned char b[65536];
	uint64_t h = 0xcbf29ce484222325ULL;
	int fd = open(path, O_RDONLY);
	for (ssize_t n; (n = read(fd, b, sizeof b)) > 0; )
		for (ssize_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001b3ULL;
	close(fd);
	return h;
}

static ino_t ino(const char *path) { struct stat s; return stat(path, &s) ? 0 : s.st_ino; }

int main(void)
{
	mount("devtmpfs", "/dev", "devtmpfs", 0, 0);
	int fd = open("/dev/console", O_RDWR);
	if (fd >= 0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); }
	setvbuf(stdout, NULL, _IOLBF, 0);

	/* before anything here opens a file or makes one: directories have their times */
	FILE *f = fopen("/manifest", "r");
	char path[512], target[512], got[512];
	unsigned mode, uid, gid, nlink, major_, minor_;
	long mtime, size;
	unsigned long long sum;
	while (f && fscanf(f, "%511s %o %u %u %u %ld %ld %llx %u %u %511s", path, &mode, &uid, &gid, &nlink, &mtime, &size, &sum,
	                   &major_, &minor_, target) == 11) {
		struct stat s;
		names++;
		if (lstat(path, &s)) { T(0, "not there"); continue; }
		T(s.st_mode == mode, "mode %o, not %o", s.st_mode, mode);
		T(s.st_uid == uid && s.st_gid == gid, "owner %u:%u, not %u:%u", s.st_uid, s.st_gid, uid, gid);
		T(S_ISDIR(mode) || s.st_nlink == nlink, "%lu names, not %u", (unsigned long)s.st_nlink, nlink);
		T(s.st_mtime == mtime, "time %ld, not %ld", (long)s.st_mtime, mtime);
		if (S_ISREG(mode)) {
			T(s.st_size == size, "size %ld, not %ld", (long)s.st_size, size);
			T(fnv(path) == sum, "other data");
		} else if (S_ISLNK(mode)) {
			ssize_t n = readlink(path, got, sizeof got - 1);
			got[n < 0 ? 0 : n] = 0;
			T(!strcmp(got, target), "a link to %s, not %s", got, target);
		} else if (S_ISCHR(mode) || S_ISBLK(mode)) {
			T(major(s.st_rdev) == major_ && minor(s.st_rdev) == minor_, "device %u:%u, not %u:%u",
			  major(s.st_rdev), minor(s.st_rdev), major_, minor_);
		}
	}
	strcpy(path, "/manifest");
	T(names > 20, "%d names in it", names);
	strcpy(path, "/links");
	T(ino("/links/a") == ino("/links/c") && ino("/links/b") == ino("/links/c"), "a, b and c are not one file");
	T(ino("/links/x") != ino("/links/other-disk"), "one file of two disks");
	T(ino("/over/first") == ino("/over/second") && ino("/over/first") != ino("/links/a"), "links across two archives");
	/* a device node made before its driver was there works now */
	strcpy(path, "/kinds/null");
	fd = open(path, O_RDWR);
	T(fd >= 0 && write(fd, "x", 1) == 1 && read(fd, got, 1) == 0, "does not work as /dev/null");
	strcpy(path, "/late");
	T(access(path, F_OK) != 0, "a part of a damaged file is there");

	printf("INITRAMFS %s: %d names, %d failures\n", fails ? "FAIL" : "OK", names, fails);
	sync();
	reboot(RB_POWER_OFF);
	for (;;) pause();
}
