/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* An ext4 filesystem with the encrypt feature is an ordinary one to write, but
 * for the files that are encrypted: without the key (Linux's
 * Documentation/filesystems/fscrypt.rst) their attributes read, statx says
 * STATX_ATTR_ENCRYPTED and they can be removed, while opening or truncating a
 * regular file, and a new name in an encrypted directory, are ENOKEY. The whole
 * filesystem was read-only, and such a file read as its bytes on the disk.
 * A 1 MiB image is built here (the on-disk format is ext4's documentation,
 * the context fscrypt.rst's policy v1), put on a loop device and mounted.
 * Usage: test_ext4key [DIR [DISK]]: DIR (default /tmp) for the image and the
 * mount, DISK a disk to write the image to instead. Needs root. OK, or FAIL lines. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/loop.h>
#include <linux/stat.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static int bad;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); bad = 1; } while (0)
#define ERR(call, e) do { errno = 0; long r_ = (long)(call); int e_ = errno; \
	if (r_ != -1 || e_ != (e)) FAIL("%s: %ld %s, expected %s", #call, r_, strerror(e_), strerror(e)); } while (0)
#define OK(call) do { if ((long)(call) == -1) FAIL("%s: %s", #call, strerror(errno)); } while (0)

#define BS 1024
#define BLOCKS 1024
#define INODES 32
static uint8_t im[BS * BLOCKS];

static void p16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void p32(uint8_t *p, uint32_t v) { p16(p, v); p16(p + 2, v >> 16); }

static void inode(int ino, uint32_t mode, int links, uint32_t block, uint32_t flags, uint32_t acl)
{
	uint8_t *i = im + 5 * BS + (ino - 1) * 128;
	p16(i, mode); p32(i + 4, BS); p16(i + 26, (uint32_t)links);
	p32(i + 28, acl ? 4 : 2); p32(i + 32, flags); p32(i + 40, block); p32(i + 104, acl);
}

static uint8_t *dirent(uint8_t *d, uint32_t ino, uint32_t len, int type, const char *name)
{
	p32(d, ino); p16(d + 4, len); d[6] = (uint8_t)strlen(name); d[7] = (uint8_t)type;
	memcpy(d + 8, name, strlen(name));
	return d + len;
}

/* 1 superblock, 2 descriptors, 3-4 bitmaps, 5-8 inodes, 9 "/", 10 /enc,
 * 11 its file, 12 the encryption context both carry */
static void image(void)
{
	uint8_t *s = im + BS;
	p32(s, INODES); p32(s + 4, BLOCKS); p32(s + 12, BLOCKS - 1 - 12); p32(s + 16, INODES - 12);
	p32(s + 20, 1); p32(s + 32, 8192); p32(s + 36, 8192); p32(s + 40, INODES);
	p16(s + 54, 0xFFFF); p16(s + 56, 0xEF53); p16(s + 58, 1); p16(s + 60, 1);
	p32(s + 76, 1); p32(s + 84, 11); p16(s + 88, 128);
	p32(s + 92, 0x8);                    /* ext_attr */
	p32(s + 96, 0x2 | 0x10000);          /* filetype, encrypt */
	memset(s + 104, 0x5a, 16);
	uint8_t *g = im + 2 * BS;
	p32(g, 3); p32(g + 4, 4); p32(g + 8, 5); p16(g + 12, BLOCKS - 1 - 12); p16(g + 14, INODES - 12); p16(g + 16, 2);
	for (int b = 0; b < BS * 8; b++)     /* bit 0 is block 1 */
		if (b < 12 || b >= BLOCKS - 1) im[3 * BS + b / 8] |= (uint8_t)(1 << b % 8);
	for (int b = 0; b < BS * 8; b++)
		if (b < 12 || b >= INODES) im[4 * BS + b / 8] |= (uint8_t)(1 << b % 8);
	inode(2, 040755, 3, 9, 0, 0);
	inode(11, 040755, 2, 10, 0x800, 12);
	inode(12, 0100644, 1, 11, 0x800, 12);
	uint8_t *d = dirent(im + 9 * BS, 2, 12, 2, ".");
	d = dirent(d, 2, 12, 2, "..");
	dirent(d, 11, BS - 24, 2, "enc");
	d = dirent(im + 10 * BS, 11, 12, 2, ".");
	d = dirent(d, 2, 12, 2, "..");
	dirent(d, 12, BS - 24, 1, "sixteen-byte-nam");   /* a name as long as a cipher block */
	memset(im + 11 * BS, 0xC5, BS);
	uint8_t *x = im + 12 * BS;
	p32(x, 0xEA020000); p32(x + 4, 2); p32(x + 8, 1);
	uint8_t *e = x + 32;
	e[0] = 1; e[1] = 9; p16(e + 2, BS - 28); p32(e + 8, 28); e[16] = 'c';
	uint8_t *c = x + BS - 28;            /* v1, AES-256-XTS, AES-256-CTS, pad 16 */
	c[0] = 1; c[1] = 1; c[2] = 4; c[3] = 2;
	memset(c + 4, 0x11, 8); memset(c + 12, 0x22, 16);
}

static int encrypted(const char *p)
{
	struct statx sx;
	memset(&sx, 0, sizeof sx);
	if (syscall(SYS_statx, AT_FDCWD, p, 0, 0, &sx)) { FAIL("statx %s: %s", p, strerror(errno)); return -1; }
	if (!(sx.stx_attributes_mask & STATX_ATTR_ENCRYPTED)) FAIL("statx %s: the mask leaves encrypted out", p);
	return (sx.stx_attributes & STATX_ATTR_ENCRYPTED) != 0;
}

static void checks(void)
{
	char f[400] = "";
	struct stat st;
	int fd;

	OK(mkdir("plain", 0755));
	OK(fd = open("plain/f", O_CREAT | O_RDWR, 0644));
	if (write(fd, "x", 1) != 1) FAIL("write: %s", strerror(errno));
	close(fd);
	if (encrypted("plain") != 0) FAIL("a plain directory says encrypted");
	if (encrypted("enc") != 1) FAIL("an encrypted directory does not say so");

	DIR *d = opendir("enc");
	struct dirent *e;
	while (d && (e = readdir(d))) if (e->d_name[0] != '.') snprintf(f, sizeof f, "enc/%s", e->d_name);
	if (d) closedir(d);
	if (!f[0]) { FAIL("an encrypted directory does not list"); return; }
	OK(stat(f, &st));
	if (encrypted(f) != 1) FAIL("an encrypted file does not say so");
	ERR(open(f, O_RDONLY), ENOKEY);
	ERR(open(f, O_WRONLY | O_TRUNC), ENOKEY);
	ERR(truncate(f, 0), ENOKEY);
	OK(fd = open(f, O_PATH));
	close(fd);
	ERR(open("enc/new", O_CREAT | O_WRONLY, 0644), ENOKEY);
	ERR(mkdir("enc/new", 0755), ENOKEY);
	ERR(symlink("x", "enc/new"), ENOKEY);
	ERR(link("plain/f", "enc/new"), ENOKEY);
	ERR(rename("plain/f", "enc/new"), ENOKEY);
	OK(chmod(f, 0600));
	OK(unlink(f));
	ERR(stat(f, &st), ENOENT);
	OK(rmdir("enc"));
}

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	char img[256], dev[32], mp[256];
	if (geteuid() != 0) { puts("OK (not root)"); return 0; }
	snprintf(img, sizeof img, "%s/ext4key.img", dir);
	snprintf(mp, sizeof mp, "%s/ext4key", dir);
	image();
	if (argc > 2) snprintf(img, sizeof img, "%s", argv[2]);
	int f = open(img, argc > 2 ? O_RDWR : O_CREAT | O_RDWR | O_TRUNC, 0600), l = -1;
	if (f < 0 || write(f, im, sizeof im) != (ssize_t)sizeof im || fsync(f)) { FAIL("write %s: %s", img, strerror(errno)); return 1; }
	if (argc > 2) snprintf(dev, sizeof dev, "%.31s", argv[2]);
	else {
		int ctl = open("/dev/loop-control", O_RDWR), nr = ctl >= 0 ? ioctl(ctl, LOOP_CTL_GET_FREE) : -1;
		snprintf(dev, sizeof dev, "/dev/loop%d", nr);
		l = nr >= 0 ? open(dev, O_RDWR) : -1;
		if (l < 0 || ioctl(l, LOOP_SET_FD, f)) { FAIL("loop device: %s", strerror(errno)); return 1; }
	}
	mkdir(mp, 0755);
	if (mount(dev, mp, "ext4", 0, NULL)) FAIL("mount: %s", strerror(errno));
	else {
		if (chdir(mp) == 0) checks();
		if (chdir("/") || umount(mp)) { FAIL("umount: %s", strerror(errno)); umount2(mp, MNT_DETACH); }
	}
	if (l >= 0) { ioctl(l, LOOP_CLR_FD, 0); close(l); unlink(img); }
	close(f);
	rmdir(mp);
	if (!bad) puts("OK");
	return bad;
}
