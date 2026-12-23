/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Two ISO 9660 discs mounted at once: each shows its own files, whichever was
 * mounted last, an unmounted one goes on for a file still open on it, and one
 * with nonsense in its directories harms neither the kernel nor the other. A
 * loop device told to go with its last user goes when that is a mount. The
 * discs are made here (ECMA-119: a volume descriptor at sector 16, directory
 * records, one extent a file) and bound to loop devices. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/loop.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

#define SEC   2048
#define DISC  64                /* sectors */
#define ROOT  20                /* the root directory's sector; its files' follow */
#define BIG   3                 /* sectors of big.txt */
#define TOP   "/tmp/isomounts"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %d ", __LINE__); printf(__VA_ARGS__); printf(" (errno=%d)\n", errno); fails++; } } while (0)

static uint8_t img[DISC * SEC];

static void both32(uint8_t *p, uint32_t v)   /* little-endian, then big-endian */
{
	for (int i = 0; i < 4; i++) { p[i] = (uint8_t)(v >> (8 * i)); p[7 - i] = p[i]; }
}

static void both16(uint8_t *p, uint16_t v)
{
	p[0] = p[3] = (uint8_t)v;
	p[1] = p[2] = (uint8_t)(v >> 8);
}

/* a directory record at p; its length */
static int record(uint8_t *p, const char *name, int nl, uint32_t extent, uint32_t size, int dir)
{
	int len = 33 + nl + !(nl & 1);
	memset(p, 0, (size_t)len);
	p[0] = (uint8_t)len;
	both32(p + 2, extent);
	both32(p + 10, size);
	p[18] = 126; p[19] = 12; p[20] = 22;
	p[25] = dir ? 2 : 0;
	both16(p + 28, 1);
	p[32] = (uint8_t)nl;
	memcpy(p + 33, name, (size_t)nl);
	return len;
}

/* A disc whose files say tag: a.txt, big.txt (every sector says which it is),
 * and dir/ with in.txt. Returns where the next root record would go. */
static int disc_make(char tag)
{
	memset(img, 0, sizeof img);
	uint8_t *v = img + 16 * SEC, *t = img + 17 * SEC, *r = img + ROOT * SEC, *d = img + (ROOT + 1) * SEC;
	v[0] = 1; memcpy(v + 1, "CD001", 5); v[6] = 1;
	memset(v + 8, ' ', 64);
	memcpy(v + 40, "DISC", 4); v[45] = (uint8_t)tag;
	both32(v + 80, DISC);
	both16(v + 120, 1); both16(v + 124, 1); both16(v + 128, SEC);
	both32(v + 132, 10);
	v[881] = 1;
	record(v + 156, "\0", 1, ROOT, SEC, 1);
	t[0] = 255; memcpy(t + 1, "CD001", 5); t[6] = 1;
	int o = record(r, "\0", 1, ROOT, SEC, 1);
	o += record(r + o, "\1", 1, ROOT, SEC, 1);
	o += record(r + o, "A.TXT;1", 7, ROOT + 2, 7, 0);
	o += record(r + o, "BIG.TXT;1", 9, ROOT + 3, BIG * SEC, 0);
	o += record(r + o, "DIR", 3, ROOT + 1, SEC, 1);
	int k = record(d, "\0", 1, ROOT + 1, SEC, 1);
	k += record(d + k, "\1", 1, ROOT, SEC, 1);
	record(d + k, "IN.TXT;1", 8, ROOT + 6, 7, 0);
	sprintf((char *)img + (ROOT + 2) * SEC, "a of %c\n", tag);
	for (int i = 0; i < BIG; i++) memset(img + (ROOT + 3 + i) * SEC, tag + i, SEC);
	sprintf((char *)img + (ROOT + 6) * SEC, "i of %c\n", tag);
	return o;
}

/* img on a loop device: its open fd, the name in dev */
static int disc_in(const char *file, char *dev)
{
	int f = open(file, O_CREAT | O_RDWR | O_TRUNC, 0600), c = open("/dev/loop-control", O_RDWR), d = -1;
	if (f < 0 || c < 0 || write(f, img, sizeof img) != (ssize_t)sizeof img) { CHECK(0, "image %s", file); return -1; }
	for (int tries = 0; tries < 20 && d < 0; tries++) {   /* another may take the free one first */
		sprintf(dev, "/dev/loop%d", ioctl(c, LOOP_CTL_GET_FREE));
		d = open(dev, O_RDWR);
		if (d >= 0 && ioctl(d, LOOP_SET_FD, f)) { close(d); d = -1; usleep(20000); }
	}
	CHECK(d >= 0, "no loop device for %s", file);
	close(f); close(c);
	return d;
}

static void disc_out(int d)
{
	ioctl(d, LOOP_CLR_FD, 0);
	close(d);
}

static int disc_mount(const char *dev, const char *at)
{
	mkdir(at, 0755);
	return mount(dev, at, "iso9660", MS_RDONLY, 0);
}

/* does the file at path begin with text? */
static int says(const char *path, const char *text)
{
	char b[16] = "";
	int f = open(path, O_RDONLY);
	ssize_t n = f < 0 ? -1 : read(f, b, sizeof b - 1);
	if (f >= 0) close(f);
	return n == (ssize_t)strlen(text) && !strcmp(b, text);
}

/* every byte of the open file f, from the start, is big.txt's of disc tag */
static int is_big(int f, char tag)
{
	static uint8_t b[BIG * SEC + 1];
	if (pread(f, b, sizeof b, 0) != BIG * SEC) return 0;
	for (int i = 0; i < BIG * SEC; i++) if (b[i] != tag + i / SEC) return 0;
	return 1;
}

/* the names in dir, sorted as they come, joined by spaces */
static const char *names(const char *dir)
{
	static char out[4096];
	size_t n = 0;
	int count = 0;
	out[0] = 0;
	DIR *d = opendir(dir);
	if (!d) return "(cannot open)";
	for (struct dirent *e; count < 5000 && (e = readdir(d)); count++)
		if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..") && n + strlen(e->d_name) + 2 < sizeof out)
			n += (size_t)sprintf(out + n, "%s%s", n ? " " : "", e->d_name);
	closedir(d);
	return count < 5000 ? out : "(no end)";
}

static void two(void)
{
	char da[32], db[32];
	disc_make('A'); int a = disc_in(TOP "/a.iso", da);
	disc_make('M'); int b = disc_in(TOP "/b.iso", db);
	CHECK(!disc_mount(da, TOP "/a"), "mount the first");
	CHECK(says(TOP "/a/a.txt", "a of A\n"), "the first, alone");
	int early = open(TOP "/a/big.txt", O_RDONLY);
	CHECK(!disc_mount(db, TOP "/b"), "mount the second");
	CHECK(says(TOP "/b/a.txt", "a of M\n"), "the second's a.txt");
	/* names asked for before the second came, and new ones */
	CHECK(says(TOP "/a/a.txt", "a of A\n"), "the first's a.txt with the second mounted");
	CHECK(says(TOP "/a/dir/in.txt", "i of A\n"), "the first's dir/in.txt with the second mounted");
	CHECK(says(TOP "/b/dir/in.txt", "i of M\n"), "the second's dir/in.txt");
	CHECK(early >= 0 && is_big(early, 'A'), "the first's big.txt, open since before");
	uint8_t *map = mmap(0, BIG * SEC, PROT_READ, MAP_PRIVATE, early, 0);
	CHECK(map != MAP_FAILED && map[0] == 'A' && map[2 * SEC] == 'C', "the first's big.txt, mapped");
	if (map != MAP_FAILED) munmap(map, BIG * SEC);
	CHECK(!strcmp(names(TOP "/a"), "a.txt big.txt dir"), "names of the first: %s", names(TOP "/a"));
	struct stat sa, sb;
	CHECK(!stat(TOP "/a/a.txt", &sa) && !stat(TOP "/b/a.txt", &sb) && sa.st_dev != sb.st_dev, "one device for both");

	CHECK(umount(TOP "/a") == -1 && errno == EBUSY, "umount with a file open");
	if (early >= 0) close(early);
	CHECK(!umount(TOP "/b"), "umount the second");
	CHECK(says(TOP "/a/dir/in.txt", "i of A\n"), "the first after the second went");
	CHECK(!disc_mount(db, TOP "/b"), "mount the second again");
	CHECK(!umount(TOP "/a"), "umount the first");
	CHECK(says(TOP "/b/dir/in.txt", "i of M\n"), "the second after the first went");
	CHECK(!umount(TOP "/b"), "umount the second, last");
	disc_out(a); disc_out(b);
}

/* open, detached, and the place taken by another disc */
static void detached(void)
{
	char da[32], db[32];
	disc_make('A'); int a = disc_in(TOP "/a.iso", da);
	disc_make('M'); int b = disc_in(TOP "/b.iso", db);
	CHECK(!disc_mount(da, TOP "/a"), "mount");
	int f = open(TOP "/a/big.txt", O_RDONLY), g = open(TOP "/a/dir/in.txt", O_RDONLY);
	CHECK(!umount2(TOP "/a", MNT_DETACH), "detach");
	CHECK(!disc_mount(db, TOP "/a"), "another disc in its place");
	CHECK(f >= 0 && is_big(f, 'A'), "a file of the detached disc");
	char x[16] = "";
	CHECK(g >= 0 && read(g, x, 15) == 7 && !strcmp(x, "i of A\n"), "another of its files: %s", x);
	CHECK(says(TOP "/a/a.txt", "a of M\n"), "the disc in its place");
	if (f >= 0) close(f);
	if (g >= 0) close(g);
	CHECK(says(TOP "/a/dir/in.txt", "i of M\n"), "the disc in its place, the other gone");
	CHECK(!umount(TOP "/a"), "umount");
	disc_out(a); disc_out(b);
}

static void read_only(void)
{
	char da[32];
	disc_make('A'); int a = disc_in(TOP "/a.iso", da);
	CHECK(mount(da, TOP "/a", "iso9660", 0, 0) == -1 && errno == EACCES, "a disc for writing");
	CHECK(!disc_mount(da, TOP "/a"), "mount");
	CHECK(open(TOP "/a/a.txt", O_WRONLY) == -1 && errno == EROFS, "open for writing");
	CHECK(open(TOP "/a/new", O_CREAT | O_WRONLY, 0600) == -1 && errno == EROFS, "create");
	CHECK(mkdir(TOP "/a/new", 0700) == -1 && errno == EROFS, "mkdir");
	CHECK(unlink(TOP "/a/a.txt") == -1 && errno == EROFS, "unlink");
	CHECK(mount(0, TOP "/a", 0, MS_REMOUNT, 0) == -1 && errno == EROFS, "remount for writing");
	struct statfs s;
	CHECK(!statfs(TOP "/a", &s) && s.f_type == 0x9660 && s.f_bsize == SEC && s.f_blocks == DISC && !s.f_bfree,
	      "statfs type=%lx bsize=%ld blocks=%ld", (long)s.f_type, (long)s.f_bsize, (long)s.f_blocks);
	CHECK(!umount(TOP "/a"), "umount");
	disc_out(a);
}

/* What is wrong with a disc, and whether it still mounts. Whatever it says, the
 * walk ends and the good disc beside it reads as before. */
static void broken(void)
{
	static const char *const how[] = {
		"record shorter than its name", "record of one byte", "record past its sector", "directory past the disc",
		"directory of 4 GiB", "directory that holds itself", "name with a slash", "no name", "file past the disc", "root past the disc",
	};
	char dg[32], db[32];
	disc_make('A'); int g = disc_in(TOP "/a.iso", dg);
	CHECK(!disc_mount(dg, TOP "/a"), "mount the good one");
	for (int i = 0; i < (int)(sizeof how / sizeof how[0]); i++) {
		int at = disc_make('M');
		uint8_t *r = img + ROOT * SEC;
		int n = record(r + at, "ODD.TXT;1", 9, ROOT + 2, 7, 0);
		switch (i) {
		case 0: r[at + 32] = 200; break;
		case 1: r[at] = 1; break;
		case 2: r[at] = 250; memmove(r + SEC - 40, r + at, 40); memset(r + at, 0, (size_t)n); r[at] = (uint8_t)n; break;
		case 3: record(r + at, "ODD", 3, 0xfffffff0u, SEC, 1); break;
		case 4: record(r + at, "ODD", 3, ROOT + 1, 0xffffffffu, 1); break;
		case 5: record(r + at, "ODD", 3, ROOT, SEC, 1); break;
		case 6: record(r + at, "../ETC;1", 8, ROOT + 2, 7, 0); break;
		case 7: r[at + 32] = 0; break;
		case 8: record(r + at, "ODD.TXT;1", 9, 0x7fffffffu, 0xffffffffu, 0); break;
		case 9: record(img + 16 * SEC + 156, "\0", 1, 0xfffffff0u, SEC, 1); break;
		}
		int b = disc_in(TOP "/b.iso", db);
		if (!disc_mount(db, TOP "/b")) {
			char x[64];
			const char *l = names(TOP "/b");
			CHECK(strcmp(l, "(no end)"), "%s: the listing has no end", how[i]);
			CHECK(!strstr(l, "/"), "%s: a name with a slash: %s", how[i], l);
			struct stat s;
			stat(TOP "/b/odd", &s);
			names(TOP "/b/odd");
			stat(TOP "/b/odd/odd/odd/odd/a.txt", &s);
			int f = open(TOP "/b/odd.txt", O_RDONLY);
			if (f >= 0) { read(f, x, sizeof x); pread(f, x, sizeof x, 0xfffff000); close(f); }
			CHECK(says(TOP "/b/a.txt", "a of M\n") || i == 9, "%s: what came before it", how[i]);
			CHECK(!umount(TOP "/b"), "%s: umount", how[i]);
		}
		disc_out(b);
		CHECK(says(TOP "/a/dir/in.txt", "i of A\n"), "%s: the good disc", how[i]);
	}
	CHECK(!umount(TOP "/a"), "umount the good one");
	disc_out(g);
}

/* What mount -o loop leaves behind: nothing. Its device is told to go with its
 * last user, and that is the mount, or a file open on a detached one. Told from
 * the outside: the image's own filesystem is busy until the device let it go. */
static void last_user(void)
{
	mkdir(TOP "/t", 0755);
	for (int lazy = 0; lazy < 2; lazy++) {
		const char *how = lazy ? "detached" : "umounted";
		char dev[32];
		CHECK(!mount("t", TOP "/t", "tmpfs", 0, 0), "%s: a filesystem for the image", how);
		disc_make('A');
		int d = disc_in(TOP "/t/a.iso", dev);
		struct loop_info64 li = { .lo_flags = LO_FLAGS_AUTOCLEAR };
		CHECK(!ioctl(d, LOOP_SET_STATUS64, &li), "%s: to go with its last user", how);
		CHECK(!disc_mount(dev, TOP "/a"), "%s: mount", how);
		close(d);
		CHECK(says(TOP "/a/a.txt", "a of A\n"), "%s: read with the node closed", how);
		CHECK(umount(TOP "/t") == -1 && errno == EBUSY, "%s: the image went under the mount", how);
		int f = lazy ? open(TOP "/a/big.txt", O_RDONLY) : -1;
		CHECK(!umount2(TOP "/a", lazy ? MNT_DETACH : 0), "%s: umount", how);
		if (lazy) {
			CHECK(is_big(f, 'A'), "%s: a file open on it", how);
			CHECK(umount(TOP "/t") == -1 && errno == EBUSY, "%s: the image went under an open file", how);
			close(f);
		}
		int r = -1;   /* a distribution's udev may look at the device for a moment */
		for (int k = 0; r && k < 100; k++) if ((r = umount(TOP "/t"))) usleep(20000);
		CHECK(!r, "%s: the device still holds the image", how);
		if (r) umount2(TOP "/t", MNT_DETACH);
	}
	rmdir(TOP "/t");
}

int main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } part[] = {
		{ "two", two }, { "detached", detached }, { "read_only", read_only }, { "broken", broken },
		{ "last_user", last_user },
	};
	alarm(60);
	mkdir(TOP, 0755); mkdir(TOP "/a", 0755); mkdir(TOP "/b", 0755);
	for (int i = 0; i < (int)(sizeof part / sizeof part[0]); i++) {
		if (argc > 1 && strcmp(argv[1], part[i].name)) continue;
		int was = fails;
		part[i].run();
		printf("%s %s\n", part[i].name, fails == was ? "ok" : "failed");
		fflush(stdout);
		umount2(TOP "/a", MNT_DETACH); umount2(TOP "/b", MNT_DETACH);
	}
	unlink(TOP "/a.iso"); unlink(TOP "/b.iso");
	rmdir(TOP "/a"); rmdir(TOP "/b"); rmdir(TOP);
	printf(fails ? "FAIL %d\n" : "OK\n", fails);
	return fails != 0;
}
