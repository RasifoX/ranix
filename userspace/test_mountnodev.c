/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A filesystem type the kernel does not have is ENODEV for mount(2) and for
 * fsopen(2), and nothing is mounted, as on Linux. The kernel's own list is
 * /proc/filesystems: every candidate below that it does not name must be
 * refused, every one it names is skipped (Linux has most of them). Ranix
 * answered 0 for cgroup, binfmt_misc, pstore, efivarfs, securityfs and
 * configfs having mounted nothing, and systemd then failed to find them.
 * Prints OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>

static const char *const cand[] = {
	"cgroup", "binfmt_misc", "pstore", "efivarfs", "securityfs", "configfs",
	"qw-no-such-fs", NULL
};

static int listed(const char *fs)
{
	FILE *f = fopen("/proc/filesystems", "r");
	char l[128];
	int yes = 0;
	while (f && fgets(l, sizeof l, f)) {
		char *t = strchr(l, '\t');
		t = t ? t + 1 : l;
		t[strcspn(t, "\n")] = 0;
		if (!strcmp(t, fs)) yes = 1;
	}
	if (f) fclose(f);
	return yes;
}

static int mounts(void)
{
	FILE *f = fopen("/proc/self/mountinfo", "r");
	int n = 0, c;
	while (f && (c = fgetc(f)) != EOF) n += c == '\n';
	if (f) fclose(f);
	return n;
}

int main(void)
{
	int bad = 0, tried = 0;
	const char *dir = "/tmp/qw-mountnodev";
	mkdir(dir, 0755);
	if (!listed("proc")) { printf("FAIL: /proc/filesystems does not list proc\n"); bad++; }
	for (int i = 0; cand[i]; i++) {
		if (listed(cand[i])) continue;
		tried++;
		int before = mounts();
		errno = 0;
		int r = mount("none", dir, cand[i], 0, NULL);
		int e = errno;
		if (r == 0) umount(dir);
		if (listed(cand[i])) { tried--; continue; }   /* loaded on demand: the kernel has it */
		errno = e;
		if (r != -1 || errno != ENODEV) {
			printf("FAIL: mount type %s: %d errno %d, want ENODEV\n", cand[i], r, errno);
			bad++;
		}
		if (mounts() != before) { printf("FAIL: mount type %s changed the mount table\n", cand[i]); bad++; }
#ifdef SYS_fsopen
		errno = 0;
		long fd = syscall(SYS_fsopen, cand[i], 0);
		if (fd != -1 || errno != ENODEV) {
			printf("FAIL: fsopen %s: %ld errno %d, want ENODEV\n", cand[i], fd, errno);
			bad++;
			if (fd >= 0) close((int)fd);
		}
#endif
	}
	rmdir(dir);
	if (!tried) { printf("FAIL: every candidate listed, nothing tried\n"); bad++; }
	printf(bad ? "FAIL\n" : "OK\n");
	return bad != 0;
}
