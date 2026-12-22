/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A device is found by its number: /sys/dev/char/MAJ:MIN (block/ for a disk) leads
 * to the device whose /sys/class entry has that number in its dev file, for every
 * class there is. udev and systemd look devices up that way: systemd counts its
 * devices again on each daemon-reload, and one it does not find is gone to it, with
 * all that is bound to it (serial-getty@ttyS0: the login on the serial line ended
 * whenever a package was installed). Prints OK, or FAIL with what is missing. */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

static int bad, seen, links;

static int text(const char *path, char *out, int cap)
{
	int fd = open(path, O_RDONLY);
	int n = fd < 0 ? -1 : (int)read(fd, out, (size_t)cap - 1);
	if (fd >= 0) close(fd);
	out[n > 0 ? n : 0] = '\0';
	out[strcspn(out, "\n")] = '\0';
	return n;
}

static void device(const char *cls, const char *name)
{
	char p[600], num[32], got[32], real[2][4096];
	snprintf(p, sizeof p, "/sys/class/%s/%s/dev", cls, name);
	if (text(p, num, sizeof num) <= 0) return;   /* one without a number: a network card */
	seen++;
	const char *kind = strcmp(cls, "block") ? "char" : "block";
	char by[80], dev[100];
	snprintf(by, sizeof by, "/sys/dev/%s/%s", kind, num);
	snprintf(dev, sizeof dev, "%s/dev", by);
	if (text(dev, got, sizeof got) <= 0) { bad = 1; printf("FAIL no %s for %s/%s\n", by, cls, name); return; }
	if (strcmp(got, num)) { bad = 1; printf("FAIL %s is %s\n", by, got); }
	p[strlen(p) - 4] = '\0';
	if (!realpath(p, real[0]) || !realpath(by, real[1]) || strcmp(real[0], real[1])) {
		bad = 1;
		printf("FAIL %s leads to %s, %s/%s to %s\n", by, real[1], cls, name, real[0]);
	}
}

/* every name /sys/dev/KIND lists is a link that leads to a device of that number */
static void listed(const char *kind)
{
	char d[40], p[400], num[32];
	snprintf(d, sizeof d, "/sys/dev/%s", kind);
	DIR *dir = opendir(d);
	if (!dir) { bad = 1; printf("FAIL no %s\n", d); return; }
	for (struct dirent *e; (e = readdir(dir)); ) {
		if (e->d_name[0] == '.') continue;
		struct stat st;
		snprintf(p, sizeof p, "%s/%s", d, e->d_name);
		if (lstat(p, &st) || !S_ISLNK(st.st_mode)) { bad = 1; printf("FAIL %s is no link\n", p); }
		snprintf(p, sizeof p, "%s/%s/dev", d, e->d_name);
		if (text(p, num, sizeof num) <= 0 || strcmp(num, e->d_name)) { bad = 1; printf("FAIL %s: %s\n", p, num); }
		links++;
	}
	closedir(dir);
}

int main(void)
{
	DIR *c = opendir("/sys/class");
	if (!c) { perror("FAIL /sys/class"); return 1; }
	for (struct dirent *e; (e = readdir(c)); ) {
		char p[300];
		if (e->d_name[0] == '.') continue;
		snprintf(p, sizeof p, "/sys/class/%s", e->d_name);
		DIR *k = opendir(p);
		if (!k) continue;
		for (struct dirent *f; (f = readdir(k)); )
			if (f->d_name[0] != '.') device(e->d_name, f->d_name);
		closedir(k);
	}
	closedir(c);
	listed("char");
	listed("block");
	/* and the terminals of /dev are there: the console and ptmx on every machine */
	static const char *const ttys[] = { "/dev/tty", "/dev/console", "/dev/ptmx" };
	for (int i = 0; i < 3; i++) {
		struct stat st;
		char p[64];
		if (stat(ttys[i], &st) || !S_ISCHR(st.st_mode)) continue;
		snprintf(p, sizeof p, "/sys/dev/char/%u:%u/uevent", major(st.st_rdev), minor(st.st_rdev));
		if (major(st.st_rdev) == 5 && access(p, R_OK)) { bad = 1; printf("FAIL %s: no %s\n", ttys[i], p); }
	}
	if (!seen) { bad = 1; printf("FAIL no device with a number in /sys/class\n"); }
	if (bad) printf("FAIL %d devices, %d links\n", seen, links);
	else puts("OK");
	return bad;
}
