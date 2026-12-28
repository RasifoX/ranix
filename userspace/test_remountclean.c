/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* An ext4 filesystem remounted read-only reads as cleanly unmounted on its
 * device: the valid flag set, no log to replay. Written to again it does not, and
 * what was written before and after is there. test_remountclean [DEVICE]: mounts it
 * on a directory of its own; with none, the filesystem mounted at /mnt.
 * First failure or OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("FAIL %d %s (errno=%d)\n", __LINE__, #c, errno); goto out; } } while (0)

static const char *mp = "/mnt";
static char dev[128];

/* 1 clean, 0 in use, -1 no such thing */
static int clean(void)
{
	uint8_t sb[1024];
	int fd = open(dev, O_RDONLY);
	if (fd < 0) return -1;
	ssize_t n = pread(fd, sb, sizeof sb, 1024);
	close(fd);
	if (n != sizeof sb || sb[0x38] != 0x53 || sb[0x39] != 0xEF) return -1;
	return (sb[0x3a] & 1) && !(sb[0x60] & 4);
}

static int put(const char *name, const char *text)
{
	char p[160];
	snprintf(p, sizeof p, "%s/%s", mp, name);
	int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) return -1;
	int r = write(fd, text, strlen(text)) == (ssize_t)strlen(text) ? fsync(fd) : -1;
	close(fd);
	return r;
}

static int has(const char *name, const char *text)
{
	char p[160], b[64] = "";
	snprintf(p, sizeof p, "%s/%s", mp, name);
	int fd = open(p, O_RDONLY);
	if (fd < 0) return 0;
	ssize_t n = read(fd, b, sizeof b - 1);
	close(fd);
	return n == (ssize_t)strlen(text) && !strcmp(b, text);
}

int main(int argc, char **argv)
{
	struct statfs s;
	int own = argc > 1 && !strncmp(argv[1], "/dev/", 5), ok = 0;
	if (own) {
		snprintf(dev, sizeof dev, "%s", argv[1]);
		mp = "/tmp/remountclean";
		mkdir(mp, 0755);
		if (mount(dev, mp, "ext4", 0, NULL)) { printf("FAIL mount %s: %s\n", dev, strerror(errno)); return 1; }
	} else {
		char d[128], m[128], t[32], o[256];
		FILE *f = fopen("/proc/mounts", "r");
		while (f && fscanf(f, "%127s %127s %31s %255s %*d %*d", d, m, t, o) == 4)
			if (!strcmp(m, mp) && !strncmp(t, "ext", 3) && !strncmp(o, "rw", 2)) strcpy(dev, d);
		if (f) fclose(f);
		if (!dev[0]) { puts("SKIP: no writable ext4 at /mnt"); return 0; }
	}
	CHECK(statfs(mp, &s) == 0 && s.f_type == 0xEF53);
	for (int i = 0; i < 3; i++) {
		char a[16];
		snprintf(a, sizeof a, "round %d", i);
		CHECK(put("rc_before", a) == 0);
		CHECK(clean() == 0);
		CHECK(mount(NULL, mp, NULL, MS_REMOUNT | MS_RDONLY, NULL) == 0);
		CHECK(clean() == 1);
		sync();
		CHECK(has("rc_before", a));
		CHECK(clean() == 1);
		CHECK(put("rc_after", a) == -1 && errno == EROFS);
		CHECK(mount(NULL, mp, NULL, MS_REMOUNT, NULL) == 0);
		CHECK(put("rc_after", a) == 0);
		CHECK(clean() == 0);
		CHECK(has("rc_before", a) && has("rc_after", a));
	}
	/* contents only, over what is there: no metadata of its own to commit */
	const char *first = mp;
	char p[160];
	snprintf(p, sizeof p, "%s/rc_after", mp);
	CHECK(mount(NULL, mp, NULL, MS_REMOUNT | MS_RDONLY, NULL) == 0 && clean() == 1);
	CHECK(mount(NULL, mp, NULL, MS_REMOUNT, NULL) == 0);
	int fd = open(p, O_WRONLY);
	CHECK(fd >= 0);
	CHECK(pwrite(fd, "R", 1, 0) == 1 && fdatasync(fd) == 0);
	close(fd);
	CHECK(clean() == 0 && has("rc_after", "Round 2"));
	/* another place that shows it: read-only as well, or writing there marks it */
	CHECK(mount(NULL, mp, NULL, MS_REMOUNT | MS_RDONLY, NULL) == 0 && clean() == 1);
	mkdir("/tmp/remountclean2", 0755);
	CHECK(mount(dev, "/tmp/remountclean2", "ext4", 0, NULL) == 0 ||
	      mount(dev, "/tmp/remountclean2", "ext4", MS_RDONLY, NULL) == 0);
	mp = "/tmp/remountclean2";
	int w = put("rc_after", "elsewhere"), c = clean();
	mp = first;
	umount("/tmp/remountclean2");
	rmdir("/tmp/remountclean2");
	CHECK(w == 0 ? c == 0 && has("rc_after", "elsewhere") : c == 1 && has("rc_after", "Round 2"));
	ok = 1;
out:
	mount(NULL, mp, NULL, MS_REMOUNT, NULL);
	snprintf(p, sizeof p, "%s/rc_before", mp);
	unlink(p);
	if (own) {   /* rc_after stays: whoever has the image can look at it */
		if (umount(mp)) { printf("FAIL umount: %s\n", strerror(errno)); return 1; }
		rmdir(mp);
	} else {
		snprintf(p, sizeof p, "%s/rc_after", mp);
		unlink(p);
	}
	if (ok) puts("OK");
	return !ok;
}
