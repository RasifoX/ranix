/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Stores made through a shared writable mapping of a file never reach the
 * file's blocks while it is an active swap area: swap owns those blocks, as
 * write(2) and pwrite(2) are refused (ETXTBSY). The file is mapped first,
 * then turned on as swap, then the mapping's first page (the swap header) and
 * another page are stored to, msync'd and unmapped. While swap is on, the
 * file must still read back as it was. Linux refuses the store itself
 * (SIGBUS from its page_mkwrite); refusing the swapon of a writably mapped
 * file closes it as well. argv[1]: a directory on ext4 (/mnt in
 * the suite). Root. First failure or OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/statvfs.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <unistd.h>

#define PG 4096
#define PAGES 256

static sigjmp_buf jb;
static void on_bus(int s) { (void)s; siglongjmp(jb, 1); }

/* the suite disk is mounted read-only until the kernel is told it is the
 * test's (as test_ovlstatleak) */
static void disk_rw(const char *dir)
{
	struct statvfs sv;
	if (statvfs(dir, &sv) || !(sv.f_flag & ST_RDONLY)) return;
	const char *dev = access("/dev/sda", 0) == 0 ? "/dev/sda" : "/dev/sata0";
	char idp[64], id[128] = {0};
	snprintf(idp, sizeof idp, "/sys/block/%s/id", dev + 5);
	int f = open(idp, O_RDONLY), d = open(dev, O_RDONLY);
	if (f >= 0 && read(f, id, sizeof id - 1) > 0) id[strcspn(id, "\n")] = 0;
	if (f >= 0) close(f);
	if (d >= 0 && id[0] && !ioctl(d, 0x12F0 /* BLKRANIXALLOW */, id)) { umount(dir); mount(dev, dir, "ext4", 0, NULL); }
	if (d >= 0) close(d);
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	const char *dir = argc > 1 && argv[1][0] == '/' && strcmp(argv[1], "/tmp") ? argv[1] : "/mnt";
	struct stat ms, rs;
	if (stat(dir, &ms) || stat("/", &rs) || ms.st_dev == rs.st_dev) { puts("SKIP no disk filesystem\nOK"); return 0; }
	disk_rw(dir);
	char p[300];
	snprintf(p, sizeof p, "%s/swapmapwb.%d", dir, getpid());
	int fd = open(p, O_CREAT | O_TRUNC | O_RDWR, 0600);
	if (fd < 0) { printf("FAIL create %s: %s\n", p, strerror(errno)); return 1; }
	static unsigned char z[PG];
	for (int i = 0; i < PAGES; i++) if (write(fd, z, PG) != PG) { puts("FAIL fill"); return 1; }
	unsigned char h[PG];
	memset(h, 0, sizeof h);
	uint32_t v = 1, last = PAGES - 1;
	memcpy(h + 1024, &v, 4);
	memcpy(h + 1028, &last, 4);
	memcpy(h + PG - 10, "SWAPSPACE2", 10);
	if (pwrite(fd, h, PG, 0) != PG || fsync(fd)) { puts("FAIL header"); return 1; }
	unsigned char *m = mmap(NULL, (size_t)PAGES * PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED) { printf("FAIL mmap: %s\n", strerror(errno)); return 1; }
	if (swapon(p, 0)) {
		printf("swapon of a writably mapped file: %s\n", strerror(errno));
		munmap(m, (size_t)PAGES * PG); close(fd); unlink(p);
		puts("OK");
		return 0;
	}
	int fail = 0;
	errno = 0;
	if (pwrite(fd, z, 16, PG) != -1 || errno != ETXTBSY) { printf("FAIL pwrite to an active swap file: %s\n", strerror(errno)); fail = 1; }
	signal(SIGBUS, on_bus);
	if (sigsetjmp(jb, 1) == 0) {
		memset(m, 0, PG);
		memset(m + 7 * PG, 0x5a, PG);
		int r = msync(m, (size_t)PAGES * PG, MS_SYNC);
		printf("msync while swap is on: %d %s\n", r, r ? strerror(errno) : "");
	} else {
		puts("the store into the active swap file's mapping was refused (SIGBUS)");
	}
	signal(SIGBUS, SIG_DFL);
	munmap(m, (size_t)PAGES * PG);
	/* what is on the disk: past any cache, as swap itself reads it */
	int d = open(p, O_RDONLY | O_DIRECT);
	static unsigned char b[PG] __attribute__((aligned(4096)));
	int rd = d >= 0 ? d : fd;
	if (pread(rd, b, PG, 0) != PG || memcmp(b + PG - 10, "SWAPSPACE2", 10)) { puts("FAIL the mapping's store reached the active swap area's header"); fail = 1; }
	if (pread(rd, b, PG, 7 * PG) != PG || b[0] == 0x5a) { puts("FAIL the mapping's store reached an active swap area's slot"); fail = 1; }
	if (d >= 0) close(d);
	if (swapoff(p)) { printf("FAIL swapoff: %s\n", strerror(errno)); fail = 1; }
	close(fd);
	unlink(p);
	if (!fail) puts("OK");
	return fail;
}
