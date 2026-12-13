/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * statx() always answers STATX_MNT_ID, as Linux does since 5.8: by path, and
 * on a descriptor (AT_EMPTY_PATH) however it was opened (O_PATH, O_DIRECTORY,
 * openat from another descriptor, a file under /proc and /sys), with the same
 * ID both ways. systemd 258 and later resolve every unit file through statx
 * on descriptors and treat a missing mount ID as an old kernel (EUNATCH):
 * Arch's systemd loaded no units at all. FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef STATX_MNT_ID
#define STATX_MNT_ID 0x1000U
#endif

static int bad;
/* the raw call and the kernel's layout (stx_mask at 0, stx_mnt_id at 0x90):
 * older C libraries leave stx_mnt_id out of their struct statx */
static int id_of(int dfd, const char *p, int flags, unsigned long long *id)
{
	unsigned char sx[256];
	memset(sx, 0, sizeof sx);
	if (syscall(SYS_statx, dfd, p, flags, STATX_TYPE | STATX_UID | STATX_INO | STATX_MNT_ID, sx)) return -errno;
	unsigned int mask;
	memcpy(&mask, sx, sizeof mask);
	if (!(mask & STATX_MNT_ID)) return -1;
	memcpy(id, sx + 0x90, sizeof *id);
	return 0;
}

static void check(const char *path, int oflags)
{
	unsigned long long a = 0, b = 0;
	int fd = open(path, oflags | O_CLOEXEC);
	if (fd < 0) { printf("FAIL open %s: %s\n", path, strerror(errno)); bad = 1; return; }
	int r1 = id_of(AT_FDCWD, path, 0, &a), r2 = id_of(fd, "", AT_EMPTY_PATH, &b);
	if (r1 || r2) { printf("FAIL %s (oflags %#x): no mount ID (path %d, fd %d)\n", path, oflags, r1, r2); bad = 1; }
	else if (a != b) { printf("FAIL %s: mount ID %llu by path, %llu by fd\n", path, a, b); bad = 1; }
	close(fd);
}

int main(void)
{
	const char *paths[] = { "/", "/usr", "/etc/passwd", "/proc/self", "/proc/self/status", "/sys/class", "/dev/null", "/tmp" };
	for (unsigned i = 0; i < sizeof paths / sizeof paths[0]; i++) {
		check(paths[i], O_PATH);
		check(paths[i], O_RDONLY);
	}
	/* opened relative to a directory descriptor, as systemd's chase does */
	int root = open("/", O_PATH | O_DIRECTORY | O_CLOEXEC);
	int usr = openat(root, "usr", O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	int lib = usr >= 0 ? openat(usr, "lib", O_PATH | O_NOFOLLOW | O_CLOEXEC) : -1;
	unsigned long long x = 0, y = 0;
	if (lib < 0 || id_of(lib, "", AT_EMPTY_PATH, &x) || id_of(AT_FDCWD, "/usr/lib", AT_SYMLINK_NOFOLLOW, &y) || x != y) {
		printf("FAIL openat chain: %llu vs %llu\n", x, y); bad = 1;
	}
	/* a symlink opened as itself (O_PATH|O_NOFOLLOW), as systemd opens each
	 * .wants/ link: its mount and st_dev are its directory's */
	unlink("/tmp/statxmntid-link");
	if (symlink("/etc/passwd", "/tmp/statxmntid-link")) { printf("FAIL symlink: %s\n", strerror(errno)); bad = 1; }
	int lk = open("/tmp/statxmntid-link", O_PATH | O_NOFOLLOW | O_CLOEXEC);
	x = y = 0;
	struct stat ls, fs;
	if (lk < 0 || id_of(lk, "", AT_EMPTY_PATH, &x) || id_of(AT_FDCWD, "/tmp/statxmntid-link", AT_SYMLINK_NOFOLLOW, &y) || x != y) {
		printf("FAIL O_PATH symlink: mount ID %llu vs %llu\n", x, y); bad = 1;
	}
	if (lk >= 0 && (fstat(lk, &fs) || lstat("/tmp/statxmntid-link", &ls) || fs.st_dev != ls.st_dev || !S_ISLNK(fs.st_mode))) {
		printf("FAIL O_PATH symlink: st_dev %lu vs %lu\n", (unsigned long)fs.st_dev, (unsigned long)ls.st_dev); bad = 1;
	}
	if (lk >= 0) close(lk);
	unlink("/tmp/statxmntid-link");
	/* and through openat2(), which systemd's chase uses first */
	struct { unsigned long long flags, mode, resolve; } how = { O_PATH | O_CLOEXEC | O_NOFOLLOW, 0, 0x02 | 0x08 /* RESOLVE_NO_MAGICLINKS|RESOLVE_BENEATH */ };
	int o2 = (int)syscall(437 /* openat2 */, root, "usr/lib", &how, sizeof how);
	x = y = 0;
	if (o2 < 0 && errno != ENOSYS) { printf("FAIL openat2: %s\n", strerror(errno)); bad = 1; }
	else if (o2 >= 0 && (id_of(o2, "", AT_EMPTY_PATH, &x) || id_of(AT_FDCWD, "/usr/lib", AT_SYMLINK_NOFOLLOW, &y) || x != y)) {
		printf("FAIL openat2 fd: %llu vs %llu\n", x, y); bad = 1;
	}
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
