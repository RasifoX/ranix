// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* Swap files and the block-map ioctls, as Linux (LTP swapon0x, swapoff0x and
 * their tse_swap helper):
 *  - a swap file preallocated with fallocate on ext4 (unwritten extents) turns
 *    on: the blocks are the file's, swap writes before it reads (Linux
 *    iomap_swapfile takes unwritten extents); Ranix took them for holes, EINVAL;
 *  - swapon with flag bits Linux does not define is EINVAL;
 *  - FIBMAP gives the filesystem block behind a file block, 0 for a hole,
 *    EINVAL for a negative block, EPERM without CAP_SYS_RAWIO; it was ENOTTY;
 *  - FIGETBSZ gives st_blksize;
 *  - FIEMAP where the filesystem keeps no extent map (tmpfs) is EOPNOTSUPP, not
 *    ENOTTY (tse_swap gave up with TBROK on it).
 * argv[1]: a directory on ext4 (/mnt in the suite), argv[2]: one on tmpfs.
 * Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)
#define PG 4096

/* mkswap's header: version 1, last page, "SWAPSPACE2" at the page's end */
static int write_header(int fd, uint32_t pages)
{
	unsigned char h[PG];
	memset(h, 0, sizeof h);
	uint32_t v = 1, last = pages - 1;
	memcpy(h + 1024, &v, 4);
	memcpy(h + 1028, &last, 4);
	memcpy(h + PG - 10, "SWAPSPACE2", 10);
	return pwrite(fd, h, PG, 0) == PG ? 0 : -1;
}

static void swapfile(const char *dir)
{
	char p[300];
	snprintf(p, sizeof p, "%s/swapfile.%d", dir, getpid());
	int fd = open(p, O_CREAT | O_TRUNC | O_RDWR, 0600);
	if (fd < 0) { CHECK(0, "create %s: %s", p, strerror(errno)); return; }
	const uint32_t pages = 256;   /* 1 MB */
	int fa = fallocate(fd, 0, 0, (off_t)pages * PG);
	CHECK(fa == 0, "fallocate the swap file: %s", strerror(errno));
	CHECK(write_header(fd, pages) == 0, "writing the swap header");
	fsync(fd);
	close(fd);
	int r = swapon(p, 0);
	CHECK(r == 0, "swapon of a preallocated (unwritten) file: %s", strerror(errno));
	if (r == 0) CHECK(swapoff(p) == 0, "swapoff: %s", strerror(errno));
	errno = 0;
	CHECK(swapon(p, 0x100000) == -1 && errno == EINVAL, "swapon with an undefined flag bit: errno %d", errno);
	CHECK(swapon(p, 0x8000 | 5) == 0 && swapoff(p) == 0, "swapon with a priority: %s", strerror(errno));
	unlink(p);
}

static void fibmap(const char *dir)
{
	char p[300];
	snprintf(p, sizeof p, "%s/fibmap.%d", dir, getpid());
	int fd = open(p, O_CREAT | O_TRUNC | O_RDWR, 0600);
	if (fd < 0) { CHECK(0, "create %s", p); return; }
	char b[PG];
	memset(b, 'x', sizeof b);
	CHECK(pwrite(fd, b, sizeof b, 0) == PG, "write");
	CHECK(ftruncate(fd, 64L * PG) == 0, "ftruncate (a hole after the first page)");
	fsync(fd);
	struct stat st;
	fstat(fd, &st);
	int bs = 0;
	CHECK(ioctl(fd, FIGETBSZ, &bs) == 0 && bs == (int)st.st_blksize, "FIGETBSZ %d, st_blksize %ld", bs, (long)st.st_blksize);
	int blk = 0;
	CHECK(ioctl(fd, FIBMAP, &blk) == 0 && blk > 0, "FIBMAP of a written block: %d (%s)", blk, strerror(errno));
	blk = 32 * PG / (bs > 0 ? bs : PG);
	CHECK(ioctl(fd, FIBMAP, &blk) == 0 && blk == 0, "FIBMAP of a hole: %d", blk);
	blk = -1;
	errno = 0;
	CHECK(ioctl(fd, FIBMAP, &blk) == -1 && errno == EINVAL, "FIBMAP of block -1: errno %d", errno);
	pid_t c = fork();
	if (c == 0) {   /* nobody: no CAP_SYS_RAWIO */
		if (setuid(65534)) _exit(2);
		int k = 0;
		_exit(ioctl(fd, FIBMAP, &k) == -1 && errno == EPERM ? 0 : 1);
	}
	int ws = 0;
	waitpid(c, &ws, 0);
	CHECK(WIFEXITED(ws) && WEXITSTATUS(ws) == 0, "FIBMAP without CAP_SYS_RAWIO was not EPERM");
	close(fd);
	unlink(p);
}

static void fiemap_none(const char *dir)
{
	char p[300];
	snprintf(p, sizeof p, "%s/fiemap.%d", dir, getpid());
	int fd = open(p, O_CREAT | O_TRUNC | O_RDWR, 0600);
	if (fd < 0) { CHECK(0, "create %s", p); return; }
	CHECK(write(fd, "abc", 3) == 3, "write");
	struct { struct fiemap f; struct fiemap_extent e[4]; } fm;
	memset(&fm, 0, sizeof fm);
	fm.f.fm_length = ~0ULL;
	fm.f.fm_extent_count = 4;
	errno = 0;
	CHECK(ioctl(fd, FS_IOC_FIEMAP, &fm) == -1 && errno == EOPNOTSUPP, "FIEMAP on tmpfs: errno %d, want EOPNOTSUPP", errno);
	close(fd);
	unlink(p);
}

int main(int argc, char **argv)
{
	const char *ext4 = argc > 1 ? argv[1] : "/mnt", *tmp = argc > 2 ? argv[2] : "/dev/shm";
	swapfile(ext4);
	fibmap(ext4);
	fiemap_none(tmp);
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
