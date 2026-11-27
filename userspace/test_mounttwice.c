/* SPDX-License-Identifier: EUPL-1.2 */
/* A disk mounted a second time shows the same filesystem, as on Linux: what one
 * mount writes the other reads at once, before any sync, and both are writable.
 * Before, the second mount was a separate instance reading the disk under the
 * first one's cache: stale contents, and a live log taken for a crash, so it
 * came up read-only with "journal needs recovery, not replayed" (Nitro, 11-24:
 * a partition scan mounting the USB stick's root and home again).
 * umount is decided per mount, as on Linux: a file open through the second mount
 * makes its umount EBUSY, while one open through the first does not hold the
 * second (before, the filesystem was counted: with two mounts neither was busy).
 * Usage: test_mounttwice DEVICE MOUNTPOINT (DEVICE mounted there, ext2). Prints OK. */
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/mount.h>

static int put(const char *p, const char *s)
{
	int fd = open(p, O_CREAT | O_WRONLY | O_TRUNC, 0644);
	if (fd < 0) return -1;
	int ok = write(fd, s, strlen(s)) == (ssize_t)strlen(s);
	close(fd);
	return ok ? 0 : -1;
}

static int get(const char *p, char *buf, size_t n)
{
	int fd = open(p, O_RDONLY);
	if (fd < 0) return -1;
	ssize_t r = read(fd, buf, n - 1);
	close(fd);
	if (r < 0) return -1;
	buf[r] = 0;
	return 0;
}

int main(int argc, char **argv)
{
	if (argc < 3) { printf("FAIL: usage\n"); return 1; }
	const char *m2 = "/tmp/mounttwice";
	char a1[256], a2[256], b1[256], b2[256], buf[64];
	snprintf(a1, sizeof a1, "%s/twice-a", argv[2]);
	snprintf(a2, sizeof a2, "%s/twice-a", m2);
	snprintf(b1, sizeof b1, "%s/twice-b", argv[2]);
	snprintf(b2, sizeof b2, "%s/twice-b", m2);
	if (put(a1, "one")) { printf("FAIL: write %s: %s\n", a1, strerror(errno)); return 1; }
	mkdir(m2, 0755);
	if (mount(argv[1], m2, "ext2", 0, NULL)) { printf("FAIL: second mount: %s\n", strerror(errno)); return 1; }
	int bad = 0;
	if (get(a2, buf, sizeof buf) || strcmp(buf, "one")) {
		printf("FAIL: the second mount reads '%s' (%s), want what the first wrote\n",
		       buf, strerror(errno));
		bad = 1;
	}
	if (!bad && put(b2, "two")) { printf("FAIL: the second mount is not writable: %s\n", strerror(errno)); bad = 1; }
	if (!bad && (get(b1, buf, sizeof buf) || strcmp(buf, "two"))) {
		printf("FAIL: the first mount does not see the second's file\n");
		bad = 1;
	}
	struct stat s1, s2;
	if (!bad && (stat(argv[2], &s1) || stat(m2, &s2) || s1.st_dev != s2.st_dev)) {
		printf("FAIL: st_dev %lu and %lu, want one filesystem\n", (unsigned long)s1.st_dev, (unsigned long)s2.st_dev);
		bad = 1;
	}
	unlink(b1);
	int f1 = open(a1, O_RDONLY), f2 = open(a2, O_RDONLY);
	if (f1 < 0 || f2 < 0) { printf("FAIL: open: %s\n", strerror(errno)); return 1; }
	if (umount(m2) == 0) { printf("FAIL: umount of the second mount went while a file was open through it\n"); return 1; }
	if (errno != EBUSY) { printf("FAIL: umount with a file open: %s, want EBUSY\n", strerror(errno)); bad = 1; }
	if (umount2(m2, 0x100) == 0 || errno != EINVAL) { printf("FAIL: umount2 with an unknown flag: want EINVAL\n"); bad = 1; }
	if (umount2(m2, MNT_EXPIRE | MNT_DETACH) == 0 || errno != EINVAL) { printf("FAIL: MNT_EXPIRE|MNT_DETACH: want EINVAL\n"); bad = 1; }
	close(f2);
	if (umount(m2)) { printf("FAIL: umount the second (a file open only through the first): %s\n", strerror(errno)); return 1; }
	close(f1);
	if (get(a1, buf, sizeof buf) || strcmp(buf, "one")) { printf("FAIL: the first mount lost its file\n"); return 1; }
	unlink(a1);
	if (bad) return 1;
	printf("OK\n");
	return 0;
}
