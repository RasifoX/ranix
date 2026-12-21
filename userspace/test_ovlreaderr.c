/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * An overlay's copy-up that cannot read the lower file fails and leaves nothing
 * in the upper layer, as Linux's ovl_copy_up: a read error taken for the end of
 * the file left a short copy that passed for the whole one. Lower is a
 * directory on /mnt's ext4 disk, whose /sys/block/DISK/io-timeout-fail makes
 * its commands fail; upper is a tmpfs. Once the disk answers again the same
 * open copies the file whole. Root. FAIL lines, then OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#define SIZE (64 * 1024)
#define T "/tmp/ovlreaderr"
static char KNOB[96], DEV[64];   /* /mnt's disk, from /proc/mounts */

static int fail;
static void check(const char *n, int ok)
{
	if (!ok) { printf("  FAIL: %s\n", n); fail = 1; }
}

static int knob(int n)
{
	int fd = open(KNOB, O_WRONLY);
	if (fd < 0) return -1;
	char b[16];
	int l = snprintf(b, sizeof b, "%d\n", n);
	int r = write(fd, b, (size_t)l) == l ? 0 : -1;
	close(fd);
	return r;
}

static const char *dev(void) { return DEV; }

/* the disk under /mnt and its knob: /dev/sda1 -> /sys/block/sda */
static int find_disk(void)
{
	FILE *f = fopen("/proc/mounts", "r");
	char d[64], m[64];
	int ok = 0;
	while (f && fscanf(f, "%63s %63s %*[^\n]", d, m) == 2)
		if (!strcmp(m, "/mnt") && !strncmp(d, "/dev/", 5)) { snprintf(DEV, sizeof DEV, "%s", d); ok = 1; }
	if (f) fclose(f);
	if (!ok) return -1;
	char name[64];
	snprintf(name, sizeof name, "%s", DEV + 5);
	for (int l = (int)strlen(name); l > 0; l--) {   /* the disk of a partition */
		snprintf(KNOB, sizeof KNOB, "/sys/block/%.*s/io-timeout-fail", l, name);
		if (access(KNOB, F_OK) == 0) return 0;
	}
	return -1;
}

/* the cache dropped: the next read goes to the disk */
static int remount(void)
{
	sync();
	if (umount("/mnt")) { printf("  umount: %s\n", strerror(errno)); return -1; }
	if (mount(dev(), "/mnt", "ext4", 0, 0)) { printf("  mount: %s\n", strerror(errno)); return -1; }
	return 0;
}

static char buf[SIZE], got[SIZE];

static int whole(const char *p)
{
	int fd = open(p, O_RDONLY);
	ssize_t r = fd < 0 ? -1 : read(fd, got, SIZE);
	if (fd >= 0) close(fd);
	return r == SIZE && !memcmp(buf, got, SIZE);
}

int main(void)
{
	struct stat st;
	if (find_disk()) { printf("no disk on /mnt with a fault knob\nFAIL\n"); return 1; }
	for (int i = 0; i < SIZE; i++) buf[i] = (char)(i / 7 + 1);
	mkdir("/mnt/ovlrd", 0755);
	int fd = open("/mnt/ovlrd/f", O_CREAT | O_TRUNC | O_WRONLY, 0644);
	check("the lower file", fd >= 0 && write(fd, buf, SIZE) == SIZE);
	if (fd >= 0) { fsync(fd); close(fd); }
	mkdir(T, 0755);
	check("tmpfs", mount("t", T, "tmpfs", 0, NULL) == 0);
	mkdir(T "/u", 0755); mkdir(T "/w", 0755); mkdir(T "/m", 0755);
	check("fresh mount", remount() == 0);
	check("overlay", mount("o", T "/m", "overlay", 0, "lowerdir=/mnt/ovlrd,upperdir=" T "/u,workdir=" T "/w") == 0);
	check("the file is seen", stat(T "/m/f", &st) == 0 && st.st_size == SIZE);
	if (fail) goto out;

	check("knob", knob(1000000) == 0);
	fd = open(T "/m/f", O_WRONLY | O_APPEND);
	check("a copy-up whose read fails is an error", fd < 0);
	if (fd >= 0) close(fd);
	knob(0);
	check("nothing is left in the upper layer", stat(T "/u/f", &st) != 0 && errno == ENOENT);

	fd = -1;
	for (int i = 0; i < 20 && fd < 0; i++) { fd = open(T "/m/f", O_WRONLY | O_APPEND); if (fd < 0) usleep(500000); }
	check("the disk answers again: the copy-up works", fd >= 0);
	if (fd >= 0) close(fd);
	check("the overlay shows the whole file", whole(T "/m/f"));
	check("the upper copy is whole", whole(T "/u/f"));
out:
	knob(0);
	umount2(T "/m", MNT_DETACH); umount2(T, MNT_DETACH); rmdir(T);
	unlink("/mnt/ovlrd/f"); rmdir("/mnt/ovlrd");
	printf("%s\n", fail ? "FAIL" : "OK");
	return fail;
}
