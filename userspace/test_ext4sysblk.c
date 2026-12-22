/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A file's block map may not reach the blocks an ext4 filesystem keeps for
 * itself, as Linux's ext4_inode_block_valid: a map pointing there reads as an
 * error (EUCLEAN), never as the metadata, and a write or a truncate through it
 * changes nothing there. The bad maps are made here, on the test's own disk:
 * two files are written, the disk is unmounted, one file's extent is pointed
 * at the inode table and the other is turned into an indirect-mapped file
 * whose first block is the block bitmap (inode checksums recomputed), and the
 * disk is mounted again. Linux looks at the map when it loads the inode, so
 * there the open already says EUCLEAN. Usage: test_ext4sysblk (needs an ext4
 * disk or partition at /mnt; SKIP without it, and /mnt is mounted again
 * whatever happens). Root. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include "mntdev.h"

static int fails;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } while (0)

static uint32_t crc32c(uint32_t crc, const void *p, size_t n)
{
	const uint8_t *b = p;
	while (n--) {
		crc ^= *b++;
		for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0x82F63B78u & -(crc & 1));
	}
	return crc;
}

static uint32_t g32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint16_t g16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static void p32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void p16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }

static char dev[64];
static int fd = -1;
static uint8_t sb[1024];
static uint32_t bs, ipg, isz, fdb, dsz, csum, seed;

static int rd(uint64_t off, void *b, size_t n) { return pread(fd, b, n, (off_t)off) == (ssize_t)n ? 0 : -1; }
static int wr(uint64_t off, const void *b, size_t n) { return pwrite(fd, b, n, (off_t)off) == (ssize_t)n ? 0 : -1; }

/* group g's descriptor field at off (lo, and hi at hioff with 64bit) */
static uint64_t gd(uint32_t g, int lo, int hi)
{
	uint8_t d[64] = {0};
	uint64_t at = (uint64_t)(fdb + 1) * bs + (uint64_t)g * dsz;
	if (rd(at, d, dsz)) return 0;
	return g32(d + lo) | (dsz >= 64 ? (uint64_t)g32(d + hi) << 32 : 0);
}

static uint64_t inode_off(uint32_t ino)
{
	uint32_t g = (ino - 1) / ipg, i = (ino - 1) % ipg;
	return gd(g, 8, 0x28) * bs + (uint64_t)i * isz;
}

static void inode_csum(uint32_t ino, uint8_t *in)
{
	if (!csum) return;
	p16(in + 0x7C, 0);
	int hi = isz > 128 && g16(in + 0x80) >= 4;
	if (hi) p16(in + 0x82, 0);
	uint32_t le = ino, gen = g32(in + 0x64);
	uint32_t c = crc32c(seed, &le, 4);
	c = crc32c(c, &gen, 4);
	c = crc32c(c, in, isz);
	p16(in + 0x7C, (uint16_t)c);
	if (hi) p16(in + 0x82, (uint16_t)(c >> 16));
}

static int mk(const char *path, char fill)
{
	char b[8192];
	memset(b, fill, sizeof b);
	int f = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (f < 0 || write(f, b, sizeof b) != (ssize_t)sizeof b || fsync(f)) { FAIL("write %s: %s", path, strerror(errno)); return -1; }
	struct stat st;
	fstat(f, &st);
	close(f);
	return (int)st.st_ino;
}

/* with /mnt unmounted: point the two files' maps into the metadata; 0, 1 for a
 * file that is not mapped as expected, -1 after a FAIL line */
static int spoil(uint32_t ia, uint32_t ib, uint64_t *itabp, uint64_t *bbmpp, uint8_t *before)
{
	fd = open(dev, O_RDWR);
	if (fd < 0 || rd(1024, sb, sizeof sb)) { FAIL("open %s", dev); return -1; }
	if (g16(sb + 0x38) != 0xEF53) { FAIL("%s: no ext4 superblock", dev); return -1; }
	bs = 1024u << g32(sb + 0x18); ipg = g32(sb + 0x28); fdb = g32(sb + 0x14);
	isz = g32(sb + 0x4C) ? g16(sb + 0x58) : 128;
	uint32_t incompat = g32(sb + 0x60), ro = g32(sb + 0x64);
	dsz = (incompat & 0x80) && g16(sb + 0xFE) > 32 ? g16(sb + 0xFE) : 32;
	csum = !!(ro & 0x400);
	seed = (incompat & 0x2000) ? g32(sb + 0x270) : crc32c(~0u, sb + 0x68, 16);

	/* a: its extent at the inode table of group 0 */
	/* the last block of group 0's inode table: no inode of ours is there, so
	 * nothing but a write through the bad map changes it */
	uint64_t itab = gd(0, 8, 0x28) + ((uint64_t)ipg * isz + bs - 1) / bs - 1, bbmp = gd(0, 0, 0x20);
	uint8_t in[1024];
	uint64_t oa = inode_off(ia);
	if (bs > 4096 || isz > sizeof in) return 1;
	if (rd(oa, in, isz)) { FAIL("read inode a"); return -1; }
	if (!(g32(in + 0x20) & 0x80000) || g16(in + 0x28) != 0xF30A || g16(in + 0x2E) != 0) return 1;
	uint8_t *x = in + 0x28 + 12;              /* the first extent */
	p32(x + 0, 0); p16(x + 4, 2); p16(x + 6, (uint16_t)(itab >> 32)); p32(x + 8, (uint32_t)itab);
	inode_csum(ia, in);
	if (wr(oa, in, isz)) { FAIL("write inode a"); return -1; }

	/* b: an indirect map whose first block is group 0's block bitmap */
	uint64_t ob = inode_off(ib);
	if (rd(ob, in, isz)) { FAIL("read inode b"); return -1; }
	p32(in + 0x20, g32(in + 0x20) & ~0x80000u);
	memset(in + 0x28, 0, 60);
	p32(in + 0x28, (uint32_t)bbmp);
	p32(in + 0x04, 4096);                    /* one block */
	inode_csum(ib, in);
	if (wr(ob, in, isz)) { FAIL("write inode b"); return -1; }
	if (rd(itab * bs, before, bs)) { FAIL("read itab"); return -1; }
	*itabp = itab;
	*bbmpp = bbmp;
	return 0;
}

int main(void)
{
	struct stat ms, rs;
	if (stat("/mnt", &ms) || stat("/", &rs) || ms.st_dev == rs.st_dev || mnt_dev("/mnt", dev, sizeof dev)) { puts("SKIP no ext4 disk at /mnt\nOK"); return 0; }
	if (mnt_make_rw("/mnt", dev)) { puts("SKIP /mnt stays read-only\nOK"); return 0; }
	int ia = mk("/mnt/sysblk-a", 'a'), ib = mk("/mnt/sysblk-b", 'b');
	if (ia < 0 || ib < 0) return 1;
	sync();
	if (umount("/mnt")) { FAIL("umount: %s", strerror(errno)); return 1; }
	uint8_t meta[4096], before[4096];
	uint64_t itab = 0, bbmp = 0;
	int r = spoil((uint32_t)ia, (uint32_t)ib, &itab, &bbmp, before);
	if (fd >= 0) { fsync(fd); close(fd); }
	if (mount(dev, "/mnt", "ext4", 0, NULL)) { FAIL("mount: %s", strerror(errno)); return 1; }
	if (r) {
		unlink("/mnt/sysblk-a");
		unlink("/mnt/sysblk-b");
		if (r < 0) return 1;
		puts("SKIP not a depth-0 extent file\nOK");
		return 0;
	}
	char got[4096];
	const char *names[2] = { "/mnt/sysblk-a", "/mnt/sysblk-b" };
	uint64_t where[2] = { itab, bbmp };
	for (int k = 0; k < 2; k++) {
		int f = open(names[k], O_RDONLY);
		if (f < 0) {
			if (errno != EUCLEAN) FAIL("open %s: %s", names[k], strerror(errno));
			continue;
		}
		ssize_t n = read(f, got, sizeof got);
		int e = errno;
		close(f);
		if (n >= 0) {
			/* compare with the metadata block it names, read from the device */
			int dfd = open(dev, O_RDONLY);
			int same = dfd >= 0 && pread(dfd, meta, bs, (off_t)(where[k] * bs)) == (ssize_t)bs &&
			           n > 0 && !memcmp(meta, got, (size_t)n < bs ? (size_t)n : bs);
			if (dfd >= 0) close(dfd);
			FAIL("%s read %zd bytes%s, want EUCLEAN", names[k], n, same ? " of filesystem metadata" : "");
		} else if (e != EUCLEAN) {
			FAIL("%s read: %s, want EUCLEAN", names[k], strerror(e));
		}
	}
	/* a write and a truncate through the bad map leave the inode table alone */
	int f = open(names[0], O_WRONLY);
	if (f >= 0) { char z[64]; memset(z, 'Z', sizeof z); (void)!write(f, z, sizeof z); fsync(f); close(f); }
	(void)!truncate(names[0], 0);
	(void)!truncate(names[1], 0);
	sync();
	if (umount("/mnt")) FAIL("umount 2: %s", strerror(errno));
	fd = open(dev, O_RDONLY);
	if (fd < 0 || rd(itab * bs, meta, bs)) FAIL("read itab 2");
	else if (memcmp(meta, before, bs)) FAIL("the inode table block changed through a file's map");
	if (fd >= 0) close(fd);
	if (mount(dev, "/mnt", "ext4", 0, NULL)) FAIL("mount 2: %s", strerror(errno));
	unlink(names[0]);
	unlink(names[1]);
	if (fails) return 1;
	puts("OK");
	return 0;
}
