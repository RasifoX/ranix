/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A cgroup's name may be as long as any file's, 255 bytes. systemd names a
 * unit's cgroup after the unit, and the unit after a device it escapes:
 * systemd-fsck@dev-disk-by\x2dpartuuid-....service is 94 bytes. Kept to 63, the
 * directory was made and then not found, the file system check failed and the
 * boot stopped in emergency mode.
 *
 * Checks, for names of 63, 64, 94 and 255 bytes: the directory is there by its
 * whole name and not by its first 63 bytes, readdir gives it back, a process
 * moved in reads the whole path from /proc/self/cgroup, rmdir takes it; two
 * names that differ after byte 63 are two cgroups.
 * Runs on Linux too (cgroup v2 on /sys/fs/cgroup, as root). */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static char base[64];

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf(" (errno %d)\n", errno); exit(1); } while (0)

static void name_of(char *b, int len, char last)
{
	int n = snprintf(b, 300, "cgname-%d-systemd-fsck@dev-disk-by\\x2dpartuuid-", (int)getpid());
	while (n < len) { b[n] = (char)('a' + n % 23); n++; }
	b[len - 1] = last;
	b[len] = 0;
}

static int listed(const char *name)
{
	DIR *d = opendir(base);
	if (!d) FAIL("opendir %s", base);
	struct dirent *e;
	int hit = 0;
	while ((e = readdir(d))) hit += !strcmp(e->d_name, name);
	closedir(d);
	return hit;
}

/* a child that moves into the cgroup and compares what /proc says */
static int seen_from_inside(const char *name)
{
	pid_t p = fork();
	if (p == 0) {
		char path[512], b[1024];
		snprintf(path, sizeof path, "%s/%s/cgroup.procs", base, name);
		int fd = open(path, O_WRONLY);
		if (fd < 0 || write(fd, "0", 1) != 1) _exit(2);
		close(fd);
		fd = open("/proc/self/cgroup", O_RDONLY);
		ssize_t n = read(fd, b, sizeof b - 1);
		if (n <= 0) _exit(3);
		b[n] = 0;
		char *l = strstr(b, "0::/");
		if (!l) _exit(4);
		l[strcspn(l, "\n")] = 0;
		_exit(strcmp(l + 4, name) ? 5 : 0);
	}
	int st = 0;
	waitpid(p, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : 99;
}

int main(void)
{
	static const char *const roots[] = { "/cgroup", "/sys/fs/cgroup" };
	static const int lens[] = { 63, 64, 94, 255 };
	char path[600], a[300], b[300], cut[64];
	struct stat st;
	for (int i = 0; i < 2 && !base[0]; i++) {
		snprintf(path, sizeof path, "%s/cgroup.procs", roots[i]);
		if (!stat(path, &st)) strcpy(base, roots[i]);
	}
	if (!base[0]) FAIL("no cgroup v2 mount");

	for (unsigned i = 0; i < sizeof lens / sizeof lens[0]; i++) {
		name_of(a, lens[i], 'x');
		snprintf(path, sizeof path, "%s/%s", base, a);
		if (mkdir(path, 0755)) FAIL("mkdir of %d bytes", lens[i]);
		if (stat(path, &st) || !S_ISDIR(st.st_mode)) FAIL("%d bytes: made, not found", lens[i]);
		if (listed(a) != 1) FAIL("%d bytes: readdir does not give it back", lens[i]);
		if (lens[i] > 63) {
			memcpy(cut, a, 63);
			cut[63] = 0;
			snprintf(path, sizeof path, "%s/%s", base, cut);
			if (!stat(path, &st)) FAIL("%d bytes: found by the first 63", lens[i]);
		}
		int r = seen_from_inside(a);
		if (r) FAIL("%d bytes: /proc/self/cgroup, step %d", lens[i], r);
		if (lens[i] > 64) {
			name_of(b, lens[i], 'y');
			snprintf(path, sizeof path, "%s/%s", base, b);
			if (mkdir(path, 0755)) FAIL("%d bytes: a second name with the same start", lens[i]);
			if (rmdir(path)) FAIL("%d bytes: rmdir of the second", lens[i]);
		}
		snprintf(path, sizeof path, "%s/%s", base, a);
		int gone = -1;
		for (int k = 0; k < 100 && (gone = rmdir(path)) && errno == EBUSY; k++) usleep(10000);
		if (gone) FAIL("%d bytes: rmdir", lens[i]);
		if (!stat(path, &st)) FAIL("%d bytes: still there after rmdir", lens[i]);
	}
	printf("OK\n");
	return 0;
}
