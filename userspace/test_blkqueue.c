/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A disk's /sys/block/NAME/queue and statx's whole struct, as Linux gives them.
 * LTP statx11 looked for queue/logical_block_size, cut the device name a letter at
 * a time while it was missing and never stopped. For every disk with a node:
 * queue/logical_block_size is a power of two from 512, hw_sector_size and
 * physical_block_size equal it, dma_alignment is 511; a partition has no queue/;
 * statx with STATX_DIOALIGN on the disk node answers with the mask and the same
 * alignments; statx writes all 256 bytes (the tail zero, as Linux); a pts past 255
 * reports its minor whole (136:300 in new_encode_dev form). Run as root. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/resource.h>
#include <termios.h>
#include <stdint.h>

#ifndef STATX_DIOALIGN
#define STATX_DIOALIGN 0x2000
#endif

struct sx {
	uint32_t mask, blksize; uint64_t attributes;
	uint32_t nlink, uid, gid; uint16_t mode, pad1;
	uint64_t ino, size, blocks, attributes_mask;
	uint64_t t[8];
	uint32_t rdev_major, rdev_minor, dev_major, dev_minor;
	uint64_t mnt_id;
	uint32_t dio_mem_align, dio_offset_align;
	uint8_t  spare[0x100 - 0xa0];
};

static int fails;
static void check(const char *what, int ok)
{
	if (!ok) { printf("FAIL %s (errno %d)\n", what, errno); fails++; }
}

static long rd(const char *p)
{
	char b[32] = {0};
	int fd = open(p, O_RDONLY);
	if (fd < 0) return -1;
	int n = (int)read(fd, b, sizeof(b) - 1);
	close(fd);
	return n > 0 ? strtol(b, NULL, 10) : -1;
}

static int do_statx(const char *path, unsigned mask, struct sx *s)
{
	memset(s, 0xAA, sizeof(*s));
	return (int)syscall(SYS_statx, AT_FDCWD, path, 0, mask, s);
}

int main(void)
{
	char p[300];
	int disks = 0;
	DIR *d = opendir("/sys/block");
	check("/sys/block lists", d != NULL);
	struct dirent *e;
	while (d && (e = readdir(d))) {
		if (e->d_name[0] == '.') continue;
		snprintf(p, sizeof(p), "/sys/block/%s/dev", e->d_name);
		if (access(p, F_OK) != 0) continue;            /* no node: kernel only */
		snprintf(p, sizeof(p), "/dev/%s", e->d_name);
		struct stat st;
		if (stat(p, &st) != 0 || !S_ISBLK(st.st_mode)) continue;
		disks++;
		char q[300];
		snprintf(q, sizeof(q), "/sys/block/%s/queue/logical_block_size", e->d_name);
		long lb = rd(q);
		char what[340];
		snprintf(what, sizeof(what), "%s logical_block_size a power of two >= 512 (%ld)", e->d_name, lb);
		check(what, lb >= 512 && !(lb & (lb - 1)));
		snprintf(q, sizeof(q), "/sys/block/%s/queue/hw_sector_size", e->d_name);
		check("hw_sector_size is the logical block", rd(q) == lb);
		snprintf(q, sizeof(q), "/sys/block/%s/queue/physical_block_size", e->d_name);
		check("physical_block_size is the logical block", rd(q) == lb);
		snprintf(q, sizeof(q), "/sys/block/%s/queue/dma_alignment", e->d_name);
		check("dma_alignment is 511", rd(q) == 511);
		struct sx s;
		check("statx on the disk node", do_statx(p, STATX_DIOALIGN, &s) == 0);
		check("STATX_DIOALIGN answered for a disk", (s.mask & STATX_DIOALIGN) != 0);
		check("dio_offset_align is the logical block", s.dio_offset_align == (uint32_t)lb);
		check("dio_mem_align is dma_alignment + 1", s.dio_mem_align == 512);
		int zero = 1;
		for (unsigned i = 0; i < sizeof(s.spare); i++) if (s.spare[i]) zero = 0;
		check("statx writes its whole struct (tail zero)", zero);
		/* the mount ID is answered, as Linux 5.8 on: STATX_MNT_ID (0x1000) with it */
		check("stx_mnt_id with STATX_MNT_ID", (s.mask & 0x1000) ? s.mnt_id != 0 : s.mnt_id == 0);
		/* a partition of it: no queue */
		snprintf(q, sizeof(q), "/sys/block/%s", e->d_name);
		DIR *pd = opendir(q);
		struct dirent *pe;
		while (pd && (pe = readdir(pd))) {
			char pp[400];
			snprintf(pp, sizeof(pp), "/sys/block/%s/%s/partition", e->d_name, pe->d_name);
			if (access(pp, F_OK) != 0) continue;
			snprintf(pp, sizeof(pp), "/sys/block/%s/%s/queue", e->d_name, pe->d_name);
			check("a partition has no queue/", access(pp, F_OK) != 0);
			break;
		}
		if (pd) closedir(pd);
	}
	if (d) closedir(d);
	check("at least one disk with a node", disks > 0);

	/* a regular file, on a memory filesystem or a disk (test_statxdio) */
	struct sx s;
	check("statx on a file", do_statx("/proc/self/exe", STATX_DIOALIGN, &s) == 0);

	/* pts past 255 */
	struct rlimit rl = { 2048, 2048 };
	setrlimit(RLIMIT_NOFILE, &rl);
	static int ms[300];
	int n = 0, num = -1;
	for (; n < 300; n++) {
		ms[n] = posix_openpt(O_RDWR | O_NOCTTY);
		if (ms[n] < 0) break;
		if (ioctl(ms[n], TIOCGPTN, &num) == 0 && num >= 256) { n++; break; }
	}
	if (num >= 256) {
		snprintf(p, sizeof(p), "/dev/pts/%d", num);
		grantpt(ms[n - 1]); unlockpt(ms[n - 1]);
		check("statx on a pts past 255", do_statx(p, 0, &s) == 0);
		check("its minor whole (136:N)", s.rdev_major == 136 && s.rdev_minor == (uint32_t)num);
	} else {
		check("a pts number past 255 was given", 0);
	}
	for (int i = 0; i < n; i++) if (ms[i] >= 0) close(ms[i]);

	puts(fails ? "FAIL" : "OK");
	return 0;
}
