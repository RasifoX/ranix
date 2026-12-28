/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /proc/devices and /proc/misc (proc(5)): two sections of "%3d name" lines with
 * the major of every device node in /dev in the section of its kind, the misc
 * minors of the nodes with major 10, and /proc/partitions and /proc/diskstats
 * with the numbers the disks' nodes have. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static unsigned char have[2][4096], minors[256];

static void devices(void)
{
	char l[128], again[128], name[64];
	int part = -1, m;
	FILE *f = fopen("/proc/devices", "r");
	CHECK(f, "/proc/devices");
	while (f && fgets(l, sizeof l, f)) {
		if (!strcmp(l, "Character devices:\n")) { CHECK(part == -1, "characters first"); part = 0; continue; }
		if (!strcmp(l, "Block devices:\n")) { CHECK(part == 0, "blocks second"); part = 1; continue; }
		if (!strcmp(l, "\n")) continue;
		if (part < 0 || sscanf(l, "%d %63s", &m, name) != 2 || m < 0 || m > 4095) { CHECK(0, "line %s", l); continue; }
		snprintf(again, sizeof again, "%3d %s\n", m, name);
		CHECK(!strcmp(l, again), "form of %s", l);
		have[part][m] = 1;
	}
	if (f) fclose(f);
	CHECK(part == 1 && have[0][1] && have[0][10], "both sections, mem and misc");
	f = fopen("/proc/misc", "r");
	CHECK(f, "/proc/misc");
	while (f && fgets(l, sizeof l, f)) {
		int ok = sscanf(l, "%d %63s", &m, name) == 2;
		snprintf(again, sizeof again, "%3d %s\n", m, name);
		CHECK(ok && !strcmp(l, again), "form of %s", l);
		if (ok && m >= 0 && m < 256) minors[m] = 1;
	}
	if (f) fclose(f);
}

static void nodes(void)
{
	DIR *d = opendir("/dev");
	struct dirent *e;
	struct stat st;
	while (d && (e = readdir(d))) {
		if (fstatat(dirfd(d), e->d_name, &st, AT_SYMLINK_NOFOLLOW)) continue;
		unsigned ma = major(st.st_rdev), mi = minor(st.st_rdev);
		if (S_ISCHR(st.st_mode)) CHECK(ma < 4096 && have[0][ma], "%s: character major %u is not listed", e->d_name, ma);
		if (S_ISBLK(st.st_mode)) CHECK(ma < 4096 && have[1][ma], "%s: block major %u is not listed", e->d_name, ma);
		if (S_ISCHR(st.st_mode) && ma == 10 && mi < 256) CHECK(minors[mi], "%s: misc minor %u is not listed", e->d_name, mi);
	}
	if (d) closedir(d);
}

static void numbers(const char *file)
{
	char l[512], name[64], p[80];
	unsigned ma, mi, blocks;
	struct stat st;
	FILE *f = fopen(file, "r");
	CHECK(f, "%s", file);
	while (f && fgets(l, sizeof l, f)) {
		if (strcmp(file, "/proc/partitions") ? sscanf(l, "%u %u %63s", &ma, &mi, name) != 3
		                                     : sscanf(l, "%u %u %u %63s", &ma, &mi, &blocks, name) != 4) continue;
		snprintf(p, sizeof p, "/dev/%s", name);
		if (stat(p, &st)) continue;
		CHECK(st.st_rdev == makedev(ma, mi), "%s: %s is %u:%u, its node %u:%u", file, name, ma, mi, major(st.st_rdev), minor(st.st_rdev));
	}
	if (f) fclose(f);
}

int main(void)
{
	devices();
	nodes();
	numbers("/proc/partitions");
	numbers("/proc/diskstats");
	if (!fails) puts("OK");
	return fails != 0;
}
