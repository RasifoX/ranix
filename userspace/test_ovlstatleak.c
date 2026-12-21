/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Looking names up through an overlay keeps no kernel memory: with an ext4
 * lower layer (a new layer inode per lookup), 120 files are stat'ed through
 * the overlay 100 times over, twice, as nobody; the second round may not grow
 * kmalloc_live (/proc/vmstat) by more than a little. A readdir through the
 * overlay and an unlink of a lower file (a whiteout) are run in between, as
 * the other paths that probe the layers. Needs the ext4 disk at /mnt (mini.sh
 * DISK=); SKIP without it, or without kmalloc_live. Root. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

#define N 120

static long live(void)
{
	char b[8192];
	int f = open("/proc/vmstat", O_RDONLY);
	if (f < 0) return -1;
	ssize_t n = read(f, b, sizeof b - 1);
	close(f);
	if (n <= 0) return -1;
	b[n] = 0;
	char *p = strstr(b, "kmalloc_live ");
	return p ? atol(p + 13) : -1;
}

static int lsall(void)
{
	int n = 0;
	char p[64];
	struct stat s;
	for (int i = 1; i <= N; i++) { snprintf(p, sizeof p, "/tmp/ovm/f%d", i); if (!stat(p, &s)) n++; }
	return n;
}

static int disk_rw(const char *dev)
{
	struct statvfs sv;
	if (statvfs("/mnt", &sv) || !(sv.f_flag & ST_RDONLY)) return 0;
	char idp[64], id[128] = {0};
	snprintf(idp, sizeof idp, "/sys/block/%s/id", dev + 5);
	int f = open(idp, O_RDONLY), d = open(dev, O_RDONLY);
	if (f >= 0 && read(f, id, sizeof id - 1) > 0) id[strcspn(id, "\n")] = 0;
	if (f >= 0) close(f);
	int r = d < 0 || !id[0] || ioctl(d, 0x12F0 /* BLKRANIXALLOW */, id) || umount("/mnt") || mount(dev, "/mnt", "ext4", 0, NULL);
	if (d >= 0) close(d);
	return r ? -1 : 0;
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	const char *dev = access("/dev/sda", 0) == 0 ? "/dev/sda" : "/dev/sata0";
	struct stat ms, rs;
	if (stat("/mnt", &ms) || stat("/", &rs) || ms.st_dev == rs.st_dev) { puts("SKIP no ext4 disk at /mnt\nOK"); return 0; }
	if (live() < 0) { puts("SKIP no kmalloc_live\nOK"); return 0; }
	if (disk_rw(dev)) { puts("SKIP /mnt stays read-only\nOK"); return 0; }
	mkdir("/mnt/ovl-l", 0755);
	char p[64];
	for (int i = 1; i <= N; i++) {
		snprintf(p, sizeof p, "/mnt/ovl-l/f%d", i);
		int f = open(p, O_WRONLY | O_CREAT, 0644);
		if (f < 0) { printf("FAIL create %s: %s\n", p, strerror(errno)); return 1; }
		close(f);
	}
	sync();
	mkdir("/tmp/ovu", 0755); mkdir("/tmp/ovw", 0755); mkdir("/tmp/ovm", 0755);
	if (mount("overlay", "/tmp/ovm", "overlay", 0, "lowerdir=/mnt/ovl-l,upperdir=/tmp/ovu,workdir=/tmp/ovw")) {
		printf("FAIL mount overlay: %s\n", strerror(errno));
		return 1;
	}
	if (lsall() != N) { printf("FAIL %d of %d names through the overlay\n", lsall(), N); return 1; }
	if (unlink("/tmp/ovm/f1")) printf("FAIL unlink of a lower file: %s\n", strerror(errno));
	DIR *d = opendir("/tmp/ovm");
	int names = 0;
	if (d) { while (readdir(d)) names++; closedir(d); }

	int pp[2];
	if (pipe(pp)) return 1;
	pid_t c = fork();
	if (c == 0) {
		if (setgid(65534) || setuid(65534)) _exit(1);
		long r[3];
		r[0] = live();
		for (int k = 1; k <= 2; k++) {
			for (int i = 0; i < 100; i++) lsall();
			DIR *dd = opendir("/tmp/ovm");
			if (dd) { while (readdir(dd)) {} closedir(dd); }
			r[k] = live();
		}
		long out[2] = { r[1] - r[0], r[2] - r[1] };
		if (write(pp[1], out, sizeof out) != sizeof out) _exit(1);
		_exit(0);
	}
	long out[2] = { 0, 0 };
	if (read(pp[0], out, sizeof out) != sizeof out) { puts("FAIL child"); return 1; }
	waitpid(c, NULL, 0);
	printf("round 1 kmalloc_live %+ld, round 2 %+ld, readdir names %d\n", out[0], out[1], names);
	umount("/tmp/ovm");
	for (int i = 1; i <= N; i++) { snprintf(p, sizeof p, "/mnt/ovl-l/f%d", i); unlink(p); }
	rmdir("/mnt/ovl-l");
	if (out[1] > 1000) { printf("FAIL the second round kept %ld allocations: lookups through the overlay leak\n", out[1]); return 1; }
	puts("OK");
	return 0;
}
