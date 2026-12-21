/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A filesystem image is the disk's word, and every size, offset and chain in
 * it is checked before it is used, as Linux's vfat, isofs and ext4 do. Small
 * images are built here in memory, put on a loop device and mounted:
 *  - vfat: a long name of 20 slots (260 UTF-16 units, longer than any FAT
 *    writer makes) lists either whole or by its 8.3 name, never cut short,
 *    and the 8.3 name opens it; a directory whose cluster chain loops back
 *    on itself ends (EIO) instead of being walked for ever.
 *  - iso9660: a directory record too short for its own name length is an
 *    error (EIO), its name is not taken from the bytes after it; the good
 *    records before it list and read.
 *  - ext4 (a copy of the test's ext4 disk, when there is one): a 64bit
 *    descriptor size that is not a power of two in 64..1024 and an inode
 *    count that is not groups times inodes per group do not mount, the
 *    unchanged copy does.
 * Usage: test_fsgeometry [DIR] (images go in DIR, default /tmp). Root. Prints
 * FAIL lines and OK at the end. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/loop.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int fails;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); fflush(stdout); fails++; } while (0)

static const char *dir = "/tmp";

static void p16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void p32(uint8_t *p, uint32_t v) { p16(p, v); p16(p + 2, v >> 16); }
static void b32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static uint32_t g16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t g32(const uint8_t *p) { return g16(p) | g16(p + 2) << 16; }

/* the image in a file, on a free loop device: its fd (the device name in dev) or -1 */
static int loop_attach(const char *img, const uint8_t *data, size_t n, char *dev, size_t devsz)
{
	int f = open(img, O_CREAT | O_RDWR | O_TRUNC, 0600);
	if (f < 0 || write(f, data, n) != (ssize_t)n) { FAIL("write %s: %s", img, strerror(errno)); if (f >= 0) close(f); return -1; }
	int ctl = open("/dev/loop-control", O_RDWR);
	int nr = ctl >= 0 ? ioctl(ctl, LOOP_CTL_GET_FREE) : -1;
	if (ctl >= 0) close(ctl);
	if (nr < 0) { FAIL("no free loop device: %s", strerror(errno)); close(f); return -1; }
	snprintf(dev, devsz, "/dev/loop%d", nr);
	int d = open(dev, O_RDWR);
	if (d < 0 || ioctl(d, LOOP_SET_FD, f) != 0) {
		FAIL("LOOP_SET_FD %s: %s", dev, strerror(errno));
		if (d >= 0) close(d);
		close(f);
		return -1;
	}
	close(f);
	return d;
}

static void loop_detach(int d, const char *img)
{
	if (d >= 0) { ioctl(d, LOOP_CLR_FD, 0); close(d); }
	unlink(img);
}

/* run fn(arg) in a child; 1 if it ended by itself within secs, 0 if it had to be killed */
static int ends_within(int secs, int (*fn)(void *), void *arg, int *code)
{
	pid_t p = fork();
	if (p == 0) _exit(fn(arg));
	for (int i = 0; i < secs * 10; i++) {
		int st;
		if (waitpid(p, &st, WNOHANG) == p) { *code = WIFEXITED(st) ? WEXITSTATUS(st) : 255; return 1; }
		usleep(100000);
	}
	kill(p, SIGKILL);
	return 0;
}

/* ── vfat ───────────────────────────────────────────────────────── */
#define FAT_SECS  2048
#define FAT_ROOT  13          /* 1 reserved + 2 FATs of 6 sectors */
#define FAT_DATA  15          /* + 2 root sectors (32 entries) */

static uint8_t fat_sum(const uint8_t *n)
{
	uint8_t s = 0;
	for (int i = 0; i < 11; i++) s = (uint8_t)(((s & 1) << 7) + (s >> 1) + n[i]);
	return s;
}

static void fat12_set(uint8_t *fat, uint32_t c, uint32_t v)
{
	uint32_t o = c + c / 2;
	if (c & 1) { fat[o] = (uint8_t)((fat[o] & 0x0F) | (v << 4)); fat[o + 1] = (uint8_t)(v >> 4); }
	else { fat[o] = (uint8_t)v; fat[o + 1] = (uint8_t)((fat[o + 1] & 0xF0) | ((v >> 8) & 0x0F)); }
}

/* FAT12, 1 MiB: in the root a 20-slot long name over LONGNA~1.TXT, and the
 * directory LOOP whose only cluster (2) is its own next, full of removed entries */
static uint8_t *fat_image(void)
{
	uint8_t *im = calloc(FAT_SECS, 512);
	if (!im) return NULL;
	uint8_t *b = im;
	memcpy(b, "\xEB\x3C\x90MSWIN4.1", 11);
	p16(b + 11, 512); b[13] = 1; p16(b + 14, 1); b[16] = 2; p16(b + 17, 32);
	p16(b + 19, FAT_SECS); b[21] = 0xF8; p16(b + 22, 6); p16(b + 24, 32); p16(b + 26, 2);
	b[38] = 0x29; memcpy(b + 43, "NO NAME    FAT12   ", 19); b[510] = 0x55; b[511] = 0xAA;
	for (int k = 0; k < 2; k++) {
		uint8_t *fat = im + (1 + 6 * k) * 512;
		fat12_set(fat, 0, 0xFF8); fat12_set(fat, 1, 0xFFF); fat12_set(fat, 2, 2);
	}
	uint8_t *de = im + FAT_ROOT * 512;
	static const uint8_t sn[11] = "LONGNA~1TXT";
	static const uint8_t pos[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
	for (int ord = 20; ord >= 1; ord--, de += 32) {
		de[0] = (uint8_t)(ord | (ord == 20 ? 0x40 : 0));
		de[11] = 0x0F; de[13] = fat_sum(sn);
		for (int i = 0; i < 13; i++) p16(de + pos[i], 0x4E00);
	}
	memcpy(de, sn, 11); de[11] = 0x20; de += 32;
	memcpy(de, "LOOP       ", 11); de[11] = 0x10; p16(de + 26, 2);
	uint8_t *c2 = im + FAT_DATA * 512;
	for (int i = 0; i < 16; i++) { memcpy(c2 + 32 * i, "\xE5OLD    TXT", 11); c2[32 * i + 11] = 0x20; }
	return im;
}

static int walk_loop_dir(void *arg)
{
	char p[128];
	snprintf(p, sizeof p, "%s/LOOP", (const char *)arg);
	DIR *d = opendir(p);
	if (!d) return errno == EIO ? 0 : 2;
	errno = 0;
	while (readdir(d)) errno = 0;
	int e = errno;
	closedir(d);
	return e == EIO ? 0 : e ? 2 : 1;   /* 1: the listing ended without saying the directory is corrupt */
}

static void fat_names(const char *mp)
{
	DIR *d = opendir(mp);
	if (!d) { FAIL("vfat: opendir: %s", strerror(errno)); return; }
	int seen = 0;
	struct dirent *e;
	while ((e = readdir(d))) {
		size_t l = strlen(e->d_name);
		if (!strcasecmp(e->d_name, "LONGNA~1.TXT")) { seen = 1; continue; }
		/* U+4E00 is E4 B8 80 in UTF-8 and '?' in a character set without it
		 * (Linux's default iso8859-1): the whole name is 260 of either */
		const char *u = (uint8_t)e->d_name[0] == 0xE4 ? "\xE4\xB8\x80" : e->d_name[0] == '?' ? "?" : NULL;
		if (!u) continue;
		size_t ul = strlen(u);
		int whole = l == 260 * ul;
		for (size_t i = 0; whole && i < l; i += ul) whole = !memcmp(e->d_name + i, u, ul);
		if (whole) seen = 1;
		else FAIL("vfat: a 260-unit long name listed cut to %zu bytes", l);
	}
	closedir(d);
	if (!seen) FAIL("vfat: the long-named entry is not listed");
	char p[160];
	snprintf(p, sizeof p, "%s/LONGNA~1.TXT", mp);
	struct stat st;
	if (stat(p, &st)) FAIL("vfat: stat by its 8.3 name: %s", strerror(errno));
}

static void case_fat(void)
{
	char img[128], dev[32], mp[128];
	snprintf(img, sizeof img, "%s/fsgeo-fat.img", dir);
	snprintf(mp, sizeof mp, "%s/fsgeo-fat", dir);
	uint8_t *im = fat_image();
	if (!im) { FAIL("vfat: no memory"); return; }
	int d = loop_attach(img, im, FAT_SECS * 512, dev, sizeof dev);
	free(im);
	if (d < 0) return;
	mkdir(mp, 0755);
	if (mount(dev, mp, "vfat", MS_RDONLY, NULL)) { FAIL("vfat: mount: %s", strerror(errno)); loop_detach(d, img); return; }
	fat_names(mp);
	int code = 0;
	if (!ends_within(60, walk_loop_dir, mp, &code)) {
		/* the walker is stuck in the kernel with the filesystem locked: leave it mounted */
		FAIL("vfat: listing a directory whose cluster chain loops did not end in 60 s");
		return;
	}
	if (code == 1) FAIL("vfat: a looping directory listed without EIO");
	else if (code) FAIL("vfat: a looping directory gave an error other than EIO");
	if (umount(mp)) FAIL("vfat: umount: %s", strerror(errno));
	loop_detach(d, img);
	rmdir(mp);
}

/* ── iso9660 ────────────────────────────────────────────────────── */
#define ISO_SECS 20

static uint8_t *iso_rec(uint8_t *r, uint32_t extent, uint32_t size, int isdir, const char *name, int nl)
{
	int len = 33 + nl;
	len += len & 1;
	r[0] = (uint8_t)len;
	p32(r + 2, extent); b32(r + 6, extent); p32(r + 10, size); b32(r + 14, size);
	r[25] = isdir ? 2 : 0;
	p16(r + 28, 1); r[30] = 0; r[31] = 1;
	r[32] = (uint8_t)nl;
	memcpy(r + 33, name, (size_t)nl);
	return r + len;
}

/* volume of 20 sectors: root at 18 with ., .., A.TXT (19, "hello"), then a
 * record of 34 bytes claiming a 40-byte name "Q...", then B.TXT */
static uint8_t *iso_image(void)
{
	uint8_t *im = calloc(ISO_SECS, 2048);
	if (!im) return NULL;
	uint8_t *pvd = im + 16 * 2048;
	pvd[0] = 1; memcpy(pvd + 1, "CD001", 5); pvd[6] = 1;
	memset(pvd + 8, ' ', 64);
	p32(pvd + 80, ISO_SECS); b32(pvd + 84, ISO_SECS);
	p16(pvd + 120, 1); pvd[122] = 0; pvd[123] = 1; p16(pvd + 124, 1); pvd[126] = 0; pvd[127] = 1;
	p16(pvd + 128, 2048); pvd[130] = 8; pvd[131] = 0;
	iso_rec(pvd + 156, 18, 2048, 1, "\0", 1);
	uint8_t *t = im + 17 * 2048;
	t[0] = 255; memcpy(t + 1, "CD001", 5); t[6] = 1;
	uint8_t *r = im + 18 * 2048;
	r = iso_rec(r, 18, 2048, 1, "\0", 1);
	r = iso_rec(r, 18, 2048, 1, "\1", 1);
	r = iso_rec(r, 19, 5, 0, "A.TXT;1", 7);
	uint8_t *bad = r;
	r = iso_rec(r, 19, 5, 0, "Q", 1);       /* 34 bytes */
	bad[32] = 40;                             /* a name longer than the record */
	iso_rec(r, 19, 5, 0, "B.TXT;1", 7);
	memcpy(im + 19 * 2048, "hello", 5);
	return im;
}

static void iso_check(const char *mp)
{
	DIR *d = opendir(mp);
	if (!d) { FAIL("iso9660: opendir: %s", strerror(errno)); return; }
	int a = 0, e = 0;
	struct dirent *de;
	errno = 0;
	for (int n = 0; n < 64 && (de = readdir(d)); n++, errno = 0) {
		if (!strcasecmp(de->d_name, "a.txt")) a = 1;
		if (de->d_name[0] == 'q' || de->d_name[0] == 'Q')
			FAIL("iso9660: a record too short for its name listed as \"%.*s\" (%zu bytes)",
			     40, de->d_name, strlen(de->d_name));
	}
	e = errno;
	closedir(d);
	if (!a) FAIL("iso9660: A.TXT before the bad record is not listed");
	if (e != EIO) FAIL("iso9660: the listing ended with %s, want EIO", e ? strerror(e) : "no error");
	char p[160], buf[16] = {0};
	snprintf(p, sizeof p, "%s/a.txt", mp);
	int f = open(p, O_RDONLY);
	if (f < 0 || read(f, buf, sizeof buf) != 5 || memcmp(buf, "hello", 5))
		FAIL("iso9660: A.TXT does not read back: %s", f < 0 ? strerror(errno) : buf);
	if (f >= 0) close(f);
}

static void case_iso(void)
{
	char img[128], dev[32], mp[128];
	snprintf(img, sizeof img, "%s/fsgeo-iso.img", dir);
	snprintf(mp, sizeof mp, "%s/fsgeo-iso", dir);
	uint8_t *im = iso_image();
	if (!im) { FAIL("iso9660: no memory"); return; }
	int d = loop_attach(img, im, ISO_SECS * 2048, dev, sizeof dev);
	free(im);
	if (d < 0) return;
	mkdir(mp, 0755);
	if (mount(dev, mp, "iso9660", MS_RDONLY, NULL)) { FAIL("iso9660: mount: %s", strerror(errno)); loop_detach(d, img); return; }
	iso_check(mp);
	if (umount(mp)) FAIL("iso9660: umount: %s", strerror(errno));
	loop_detach(d, img);
	rmdir(mp);
}

/* ── ext4 ───────────────────────────────────────────────────────── */
static uint32_t crc32c(uint32_t crc, const void *p, size_t n)
{
	const uint8_t *b = p;
	while (n--) {
		crc ^= *b++;
		for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0x82F63B78u & -(crc & 1));
	}
	return crc;
}

/* group 0's descriptor checksum over dsz bytes and the superblock's, as Linux */
static void e4_resum(uint8_t *im, uint32_t dsz)
{
	uint8_t *sb = im + 1024;
	uint32_t bs = 1024u << g32(sb + 0x18), fdb = g32(sb + 0x14);
	if (!(g32(sb + 0x64) & 0x400)) return;
	uint32_t seed = (g32(sb + 0x60) & 0x2000) ? g32(sb + 0x270) : crc32c(~0u, sb + 0x68, 16);
	uint8_t *gd = im + (uint64_t)(fdb + 1) * bs, zero[2] = { 0, 0 }, le0[4] = { 0, 0, 0, 0 };
	uint32_t c = crc32c(seed, le0, 4);
	c = crc32c(c, gd, 0x1E);
	c = crc32c(c, zero, 2);
	c = crc32c(c, gd + 0x20, dsz - 0x20);
	p16(gd + 0x1E, c & 0xFFFF);
	p32(sb + 0x3FC, crc32c(~0u, sb, 0x3FC));
}

/* mount the image (read-only) and say whether it mounted */
static int e4_mounts(const char *what, const uint8_t *im, size_t n)
{
	char img[128], dev[32], mp[128];
	snprintf(img, sizeof img, "%s/fsgeo-e4.img", dir);
	snprintf(mp, sizeof mp, "%s/fsgeo-e4", dir);
	int d = loop_attach(img, im, n, dev, sizeof dev);
	if (d < 0) return -1;
	mkdir(mp, 0755);
	int ok = mount(dev, mp, "ext4", MS_RDONLY, NULL) == 0;
	int e = errno;
	if (ok && umount(mp)) FAIL("ext4 %s: umount: %s", what, strerror(errno));
	loop_detach(d, img);
	rmdir(mp);
	if (!ok && strcmp(what, "unchanged") == 0) FAIL("ext4: the unchanged copy does not mount: %s", strerror(e));
	return ok;
}

static void case_ext4(void)
{
	const char *dk = access("/dev/sda", 0) == 0 ? "/dev/sda" : "/dev/sata0";
	struct stat ms, rs;
	if (stat("/mnt", &ms) || stat("/", &rs) || ms.st_dev == rs.st_dev) { puts("SKIP ext4: no ext4 disk at /mnt"); return; }
	sync();
	int f = open(dk, O_RDONLY);
	off_t n = f >= 0 ? lseek(f, 0, SEEK_END) : -1;
	if (f < 0 || n <= 0 || n > (128 << 20)) { puts("SKIP ext4: disk not readable or larger than 128 MiB"); if (f >= 0) close(f); return; }
	uint8_t *im = malloc((size_t)n), *orig = malloc(65536);
	if (!im || !orig || pread(f, im, (size_t)n, 0) != n) { FAIL("ext4: read %s", dk); close(f); free(im); free(orig); return; }
	close(f);
	uint8_t *sb = im + 1024;
	if (g16(sb + 0x38) != 0xEF53) { puts("SKIP ext4: not ext4"); free(im); free(orig); return; }
	memcpy(orig, im, 65536);
	if (e4_mounts("unchanged", im, (size_t)n) == 1) {
		if (g32(sb + 0x60) & 0x80) {
			static const uint32_t bad[] = { 40, 48 };
			for (unsigned i = 0; i < 2; i++) {
				memcpy(im, orig, 65536);
				p16(sb + 0xFE, bad[i]);
				e4_resum(im, bad[i]);
				if (e4_mounts("desc", im, (size_t)n) == 1) FAIL("ext4: descriptor size %u mounted", bad[i]);
			}
		} else puts("SKIP ext4: not 64bit, descriptor size fixed");
		memcpy(im, orig, 65536);
		p32(sb, g32(sb) + 1);
		e4_resum(im, (g32(sb + 0x60) & 0x80) && g16(sb + 0xFE) > 32 ? g16(sb + 0xFE) : 32);
		if (e4_mounts("count", im, (size_t)n) == 1) FAIL("ext4: inode count of groups times per group plus one mounted");
	}
	free(im);
	free(orig);
}

int main(int argc, char **argv)
{
	if (argc > 1) dir = argv[1];
	case_iso();
	case_ext4();
	case_fat();   /* last: on a kernel that walks the loop for ever its mount stays locked */
	if (fails) return 1;
	puts("OK");
	return 0;
}
