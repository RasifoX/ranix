// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* Every block device's sysfs directory has Linux's uevent: MAJOR and MINOR as
 * its dev file says, DEVNAME its name, DEVTYPE disk or partition (with PARTN),
 * and /sys/dev/block/MAJ:MIN/uevent is the same file (LTP's tst_find_backing_dev
 * reads DEVNAME there; ioctl_loop05 broke without it). Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <dirent.h>
#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static int slurp(const char *p, char *b, int n)
{
	FILE *f = fopen(p, "r");
	if (!f) return -1;
	int r = (int)fread(b, 1, n - 1, f);
	fclose(f);
	b[r < 0 ? 0 : r] = 0;
	return r;
}

static void check_dev(const char *dir, const char *name, int part)
{
	char p[512], ue[512], dev[64], want[128];
	snprintf(p, sizeof p, "%s/uevent", dir);
	CHECK(slurp(p, ue, sizeof ue) > 0, "%s has no uevent", dir);
	snprintf(want, sizeof want, "DEVNAME=%s\n", name);
	CHECK(strstr(ue, want) != NULL, "%s: no %s", p, want);
	CHECK(strstr(ue, part ? "DEVTYPE=partition\n" : "DEVTYPE=disk\n") != NULL, "%s: wrong DEVTYPE", p);
	if (part) CHECK(strstr(ue, "PARTN=") != NULL, "%s: no PARTN", p);
	snprintf(p, sizeof p, "%s/dev", dir);
	if (slurp(p, dev, sizeof dev) > 0) {
		unsigned ma = 0, mi = 0;
		sscanf(dev, "%u:%u", &ma, &mi);
		snprintf(want, sizeof want, "MAJOR=%u\nMINOR=%u\n", ma, mi);
		CHECK(strstr(ue, want) != NULL, "%s: the numbers are not %u:%u", dir, ma, mi);
		char ue2[512];
		snprintf(p, sizeof p, "/sys/dev/block/%u:%u/uevent", ma, mi);
		CHECK(slurp(p, ue2, sizeof ue2) > 0 && !strcmp(ue, ue2), "%s differs from %s/uevent", p, dir);
	}
}

int main(void)
{
	DIR *d = opendir("/sys/block");
	struct dirent *e;
	int disks = 0;
	while (d && (e = readdir(d))) {
		if (e->d_name[0] == '.') continue;
		char dir[300];
		snprintf(dir, sizeof dir, "/sys/block/%s", e->d_name);
		check_dev(dir, e->d_name, 0);
		disks++;
		DIR *s = opendir(dir);
		struct dirent *c;
		while (s && (c = readdir(s))) {
			if (strncmp(c->d_name, e->d_name, strlen(e->d_name)) || !c->d_name[strlen(e->d_name)]) continue;
			char sub[600];
			snprintf(sub, sizeof sub, "%s/%s", dir, c->d_name);
			check_dev(sub, c->d_name, 1);
		}
		if (s) closedir(s);
	}
	if (d) closedir(d);
	CHECK(disks > 0, "no disks in /sys/block");
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
