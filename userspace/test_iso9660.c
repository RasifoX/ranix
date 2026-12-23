/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ISO 9660 as install images and cloud seed discs use it. Three small discs are
 * made in memory, put on loop devices and mounted, more than one at a time:
 *  - Rock Ridge: long names in their own case, also over two entries and a
 *    continuation area; modes, owners, link counts, times; symlinks with every
 *    kind of component; a device and a FIFO; a directory moved up out of its
 *    place (CL, PL, RE); a file of two extents that do not follow each other.
 *  - Joliet: Unicode names, found in any case.
 *  - plain: names in lower case without their version.
 * And the mount itself: options that change owners and modes, that leave out Rock
 * Ridge or Joliet, and what /proc/mounts shows of them; an unknown one is EINVAL;
 * for writing it is EACCES. A file left open outlives a lazy unmount. A disc
 * whose entries lead nowhere ends in errors, not in a hang.
 * Usage: test_iso9660 [DIR] (images go in DIR, default /tmp). Root. */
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
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define SEC 2048
#define SECTORS 40

static int fails;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); fflush(stdout); fails++; } while (0)
#define CHECK(ok, ...) do { if (!(ok)) FAIL(__VA_ARGS__); } while (0)

static const char *dir = "/tmp";

/* ── making a disc ─────────────────────────────────────────────── */

static void both16(uint8_t *p, uint32_t v) { p[0] = p[3] = (uint8_t)v; p[1] = p[2] = (uint8_t)(v >> 8); }
static void both32(uint8_t *p, uint32_t v)
{
	for (int i = 0; i < 4; i++) p[i] = p[7 - i] = (uint8_t)(v >> (8 * i));
}

/* the system use entries of one record, or of a continuation area */
typedef struct { uint8_t b[512]; int n; } su_t;

static uint8_t *su_add(su_t *s, const char *sig, int len)
{
	uint8_t *p = s->b + s->n;
	memset(p, 0, (size_t)len);
	p[0] = (uint8_t)sig[0]; p[1] = (uint8_t)sig[1]; p[2] = (uint8_t)len; p[3] = 1;
	s->n += len;
	return p;
}

static void su_px(su_t *s, uint32_t mode, uint32_t nlink, uint32_t uid, uint32_t gid)
{
	uint8_t *p = su_add(s, "PX", 36);
	both32(p + 4, mode); both32(p + 12, nlink); both32(p + 20, uid); both32(p + 28, gid);
}

static void su_nm(su_t *s, int more, const char *name)
{
	size_t n = strlen(name);
	uint8_t *p = su_add(s, "NM", 5 + (int)n);
	p[4] = more ? 1 : 0;
	memcpy(p + 5, name, n);
}

/* changed at 2001-09-09 01:46:40 UTC, written as one hour east of it: 1000000000 */
static void su_tf(su_t *s)
{
	static const uint8_t when[7] = { 101, 9, 9, 2, 46, 40, 4 };
	uint8_t *p = su_add(s, "TF", 12);
	p[4] = 2;
	memcpy(p + 5, when, 7);
}

/* one symlink component: flags, and its text */
static void su_sl(su_t *s, int more, int fl, const char *text)
{
	size_t n = strlen(text);
	uint8_t *p = su_add(s, "SL", 7 + (int)n);
	p[4] = more ? 1 : 0;
	p[5] = (uint8_t)fl;
	p[6] = (uint8_t)n;
	memcpy(p + 7, text, n);
}

static void su_block(su_t *s, const char *sig, uint32_t sector) { both32(su_add(s, sig, 12) + 4, sector); }

static void su_ce(su_t *s, uint32_t sector, uint32_t off, uint32_t len)
{
	uint8_t *p = su_add(s, "CE", 28);
	both32(p + 4, sector); both32(p + 12, off); both32(p + 20, len);
}

static uint8_t *rec(uint8_t *r, uint32_t sector, uint32_t size, int flags, const void *name, int nl, const su_t *s)
{
	static const uint8_t made[7] = { 100, 1, 1, 0, 0, 0, 0 };   /* 2000-01-01 */
	int at = 33 + nl + !(nl & 1), len = at + (s ? s->n : 0);
	len += len & 1;
	if (len > 255) { FAIL("a record of %d bytes in this test's own disc", len); return r; }
	r[0] = (uint8_t)len;
	both32(r + 2, sector); both32(r + 10, size);
	memcpy(r + 18, made, 7);
	r[25] = (uint8_t)flags;
	both16(r + 28, 1);
	r[32] = (uint8_t)nl;
	memcpy(r + 33, name, (size_t)nl);
	if (s) memcpy(r + at, s->b, (size_t)s->n);
	return r + len;
}

static uint8_t *dots(uint8_t *im, uint32_t self, uint32_t up, const su_t *s)
{
	uint8_t *r = rec(im + self * SEC, self, SEC, 2, "\0", 1, s);
	return rec(r, up, SEC, 2, "\1", 1, NULL);
}

/* a volume descriptor at sector 16 + n; type 255 ends them */
static void descriptor(uint8_t *im, int n, int type, const char *escape, uint32_t root)
{
	uint8_t *d = im + (16 + n) * SEC;
	d[0] = (uint8_t)type;
	memcpy(d + 1, "CD001", 5);
	d[6] = 1;
	if (type == 255) return;
	memset(d + 8, ' ', 64);
	both32(d + 80, SECTORS);
	if (escape) memcpy(d + 88, escape, 3);
	both16(d + 120, 1); both16(d + 124, 1); both16(d + 128, SEC);
	rec(d + 156, root, SEC, 2, "\0", 1, NULL);
	memset(d + 156 + 18, 0, 7);   /* its times are the directory's own word, not this record's */
}

#define LONG_A "A Long Name, In Two Pieces And Then"
#define LONG_B " Some More Of It Elsewhere.Text"
#define HELLO  "hello from the disc\n"
#define TAIL   "the second extent\n"
enum { ROOT = 20, SUB, MOVED, DEEP, AREA, DATA, BIG1, JROOT, BIG2, INSIDE };

/* with Rock Ridge; its broken twin has entries that lead nowhere */
static uint8_t *disc_rock(int broken)
{
	uint8_t *im = calloc(SECTORS, SEC);
	if (!im) return NULL;
	descriptor(im, 0, 1, NULL, ROOT);
	descriptor(im, 1, 255, NULL, 0);
	memcpy(im + DATA * SEC, HELLO, strlen(HELLO));
	memcpy(im + INSIDE * SEC, "moved\n", 6);
	for (int i = 0; i < SEC; i++) im[BIG1 * SEC + i] = (uint8_t)(i * 7);
	memcpy(im + BIG2 * SEC, TAIL, strlen(TAIL));

	su_t s = { .n = 0 }, more = { .n = 0 };
	uint8_t *p = su_add(&s, "SP", 7);
	p[4] = 0xBE; p[5] = 0xEF;
	su_px(&s, 040755, 4, 0, 0);
	su_ce(&s, AREA, 0, 18);
	p = su_add(&more, "ER", 18);
	p[4] = 10; p[7] = 1;
	memcpy(p + 8, "RRIP_1991A", 10);
	memcpy(im + AREA * SEC, more.b, 18);
	uint8_t *r = dots(im, ROOT, ROOT, &s);

	su_t f = { .n = 0 };
	su_nm(&f, 1, LONG_A); su_px(&f, 0100640, 2, 1000, 1001); su_tf(&f);
	more.n = 0;
	su_nm(&more, 0, LONG_B);
	memcpy(im + AREA * SEC + 100, more.b, (size_t)more.n);
	su_ce(&f, broken ? 5000 : AREA, 100, (uint32_t)more.n);
	r = rec(r, DATA, (uint32_t)strlen(HELLO), 0, "ALONGNAM.TXT;1", 14, &f);

	/* "sub/../sub/inside", one name of it in two pieces, then "/etc" */
	su_t l = { .n = 0 };
	su_nm(&l, 0, "link"); su_px(&l, 0120777, 1, 0, 0);
	su_sl(&l, 1, 0, "sub"); su_sl(&l, 1, 4, ""); su_sl(&l, 1, 2, ""); su_sl(&l, 1, 1, "s"); su_sl(&l, 1, 0, "ub"); su_sl(&l, 0, 0, "inside");
	if (broken) l.b[l.n - 7] = 200;   /* longer than what holds it */
	r = rec(r, 0, 0, 0, "LINK.;1", 7, &l);
	l.n = 0;
	su_nm(&l, 0, "root link"); su_px(&l, 0120777, 1, 0, 0); su_sl(&l, 1, 8, ""); su_sl(&l, 0, 0, "etc");
	r = rec(r, 0, 0, 0, "ROOTLINK.;1", 11, &l);

	/* the rest of a link's text, or all of it, beyond the disc's end */
	for (int i = 0; broken && i < 2; i++) {
		l.n = 0;
		su_nm(&l, 0, i ? "none" : "cut"); su_px(&l, 0120777, 1, 0, 0);
		if (!i) su_sl(&l, 1, 0, "start");
		su_ce(&l, 5000, 0, 40);
		r = rec(r, 0, 0, 0, i ? "NONE.;1" : "CUT.;1", i ? 7 : 6, &l);
	}

	su_t n = { .n = 0 };
	su_nm(&n, 0, "zero"); su_px(&n, 020666, 1, 0, 0);
	p = su_add(&n, "PN", 20);
	both32(p + 4, 1); both32(p + 12, 5);
	r = rec(r, 0, 0, 0, "ZERO.;1", 7, &n);
	n.n = 0;
	su_nm(&n, 0, "pipe"); su_px(&n, 010644, 1, 0, 0);
	r = rec(r, 0, 0, 0, "PIPE.;1", 7, &n);

	/* 2048 bytes here and the rest three sectors on */
	n.n = 0;
	su_nm(&n, 0, "big"); su_px(&n, 0100755, 1, 0, 0);
	r = rec(r, BIG1, SEC, 0x80, "BIG.;1", 6, &n);
	r = rec(r, BIG2, (uint32_t)strlen(TAIL), 0, "BIG.;1", 6, &n);
	n.n = 0;
	su_nm(&n, 0, "sub"); su_px(&n, 040750, 3, 5, 6);
	r = rec(r, SUB, SEC, 2, "SUB", 3, &n);
	n.n = 0;
	su_nm(&n, 0, "rr_moved"); su_px(&n, 040755, 3, 0, 0);
	r = rec(r, MOVED, SEC, 2, "RR_MOVED", 8, &n);
	n.n = 0;
	su_nm(&n, 0, "last"); su_px(&n, 0100444, 1, 0, 0);
	rec(r, DATA, (uint32_t)strlen(HELLO), 0, "LAST.;1", 7, &n);

	/* sub/Deep Place is what lies in rr_moved, and is not shown there */
	su_t self = { .n = 0 };
	su_px(&self, 040750, 3, 5, 6);
	r = dots(im, SUB, ROOT, &self);
	n.n = 0;
	su_nm(&n, 0, "inside"); su_px(&n, 0100444, 1, 0, 0);
	r = rec(r, INSIDE, 6, 0, "INSIDE.;1", 9, &n);
	n.n = 0;
	su_nm(&n, 0, "Deep Place"); su_px(&n, 0100444, 1, 0, 0); su_block(&n, "CL", broken ? 7777 : DEEP);
	rec(r, DEEP, SEC, 0, "DEEP.;1", 7, &n);
	r = dots(im, MOVED, ROOT, NULL);
	n.n = 0;
	su_nm(&n, 0, "Deep Place"); su_px(&n, 040711, 2, 7, 8); su_add(&n, "RE", 4);
	rec(r, DEEP, SEC, 2, "DEEP", 4, &n);
	self.n = 0;
	su_px(&self, 040711, 2, 7, 8);
	r = rec(im + DEEP * SEC, DEEP, SEC, 2, "\0", 1, &self);
	n.n = 0;
	su_block(&n, "PL", SUB);
	r = rec(r, MOVED, SEC, 2, "\1", 1, &n);
	n.n = 0;
	su_nm(&n, 0, "found"); su_px(&n, 0100400, 1, 0, 0);
	rec(r, INSIDE, 6, 0, "FOUND.;1", 8, &n);
	return im;
}

/* a name as Joliet has it, from code units */
static int jname(uint8_t *o, const uint16_t *s, int n)
{
	for (int i = 0; i < n; i++) { o[2 * i] = (uint8_t)(s[i] >> 8); o[2 * i + 1] = (uint8_t)s[i]; }
	return 2 * n;
}

static uint8_t *disc_joliet(void)
{
	uint8_t *im = calloc(SECTORS, SEC), nm[64];
	if (!im) return NULL;
	descriptor(im, 0, 1, NULL, ROOT);
	descriptor(im, 1, 2, "%/E", JROOT);
	descriptor(im, 2, 255, NULL, 0);
	memcpy(im + DATA * SEC, HELLO, strlen(HELLO));
	uint8_t *r = dots(im, ROOT, ROOT, NULL);
	rec(r, DATA, (uint32_t)strlen(HELLO), 0, "SOMENAME.TXT;1", 14, NULL);
	r = dots(im, JROOT, JROOT, NULL);
	static const uint16_t a[] = { 'S', 'o', 'm', 'e', ' ', 'N', 0xE4, 'm', 'e', 0x540D, 0xD83D, 0xDE00, '.', 't', 'x', 't', ';', '1' };
	r = rec(r, DATA, (uint32_t)strlen(HELLO), 0, nm, jname(nm, a, 18), NULL);
	static const uint16_t b[] = { 'M', 'i', 'x', 'e', 'd' };
	rec(r, SUB, SEC, 2, nm, jname(nm, b, 5), NULL);
	dots(im, SUB, JROOT, NULL);
	return im;
}

static uint8_t *disc_plain(void)
{
	uint8_t *im = calloc(SECTORS, SEC);
	if (!im) return NULL;
	descriptor(im, 0, 1, NULL, ROOT);
	descriptor(im, 1, 255, NULL, 0);
	memcpy(im + DATA * SEC, HELLO, strlen(HELLO));
	uint8_t *r = dots(im, ROOT, ROOT, NULL);
	r = rec(r, DATA, (uint32_t)strlen(HELLO), 0, "README.TXT;1", 12, NULL);
	r = rec(r, DATA, (uint32_t)strlen(HELLO), 0, "NOEXT.;1", 8, NULL);
	rec(r, DATA, (uint32_t)strlen(HELLO), 0, "TWO.B;2", 7, NULL);
	return im;
}

/* ── mounting it ───────────────────────────────────────────────── */

typedef struct { char dev[32], img[160], mp[160]; int fd; } disc_t;

/* im written to a file, on a free loop device, with a directory to mount it on */
static int disc_open(disc_t *d, const char *name, uint8_t *im)
{
	d->fd = -1;
	snprintf(d->img, sizeof d->img, "%s/iso-%s.img", dir, name);
	snprintf(d->mp, sizeof d->mp, "%s/iso-%s", dir, name);
	int f = im ? open(d->img, O_CREAT | O_RDWR | O_TRUNC, 0600) : -1;
	if (f < 0 || write(f, im, SECTORS * SEC) != SECTORS * SEC) {
		FAIL("write %s: %s", d->img, strerror(errno));
		if (f >= 0) close(f);
		free(im);
		return -1;
	}
	free(im);
	int ctl = open("/dev/loop-control", O_RDWR);
	int nr = ctl >= 0 ? ioctl(ctl, LOOP_CTL_GET_FREE) : -1;
	if (ctl >= 0) close(ctl);
	snprintf(d->dev, sizeof d->dev, "/dev/loop%d", nr);
	int l = nr >= 0 ? open(d->dev, O_RDWR) : -1;
	if (l < 0 || ioctl(l, LOOP_SET_FD, f)) {
		FAIL("no loop device: %s", strerror(errno));
		if (l >= 0) close(l);
		close(f);
		return -1;
	}
	close(f);
	mkdir(d->mp, 0755);
	d->fd = l;
	return 0;
}

static void disc_close(disc_t *d)
{
	if (d->fd >= 0) { ioctl(d->fd, LOOP_CLR_FD, 0); close(d->fd); }
	unlink(d->img);
	rmdir(d->mp);
}

static int disc_mount(const disc_t *d, const char *opts)
{
	if (!mount(d->dev, d->mp, "iso9660", MS_RDONLY, opts)) return 0;
	FAIL("mount %s with \"%s\": %s", d->mp, opts ? opts : "", strerror(errno));
	return -1;
}

static void disc_umount(const disc_t *d)
{
	CHECK(!umount(d->mp), "umount %s: %s", d->mp, strerror(errno));
}

static const char *in(const disc_t *d, const char *name)
{
	static char p[4][512];
	static int k;
	k = (k + 1) & 3;
	snprintf(p[k], sizeof p[k], "%s/%s", d->mp, name);
	return p[k];
}

/* the whole file: how long, or -1 */
static ssize_t slurp(const char *p, char *buf, size_t cap)
{
	int f = open(p, O_RDONLY);
	if (f < 0) return -1;
	ssize_t n = 0, k;
	while ((size_t)n < cap && (k = read(f, buf + n, cap - (size_t)n)) > 0) n += k;
	close(f);
	return n;
}

static void holds(const disc_t *d, const char *name, const char *want)
{
	char b[256];
	ssize_t n = slurp(in(d, name), b, sizeof b);
	if (n < 0) FAIL("%s: open: %s", in(d, name), strerror(errno));
	else CHECK((size_t)n == strlen(want) && !memcmp(b, want, (size_t)n), "%s: %zd bytes of something else", in(d, name), n);
}

/* its names, sorted by their first letters, each after a '|' */
static const char *names(const disc_t *d, const char *sub)
{
	static char all[1024];
	struct dirent **e;
	size_t k = 0;
	int n = scandir(in(d, sub), &e, NULL, alphasort);
	all[0] = '\0';
	if (n < 0) FAIL("%s: scandir: %s", in(d, sub), strerror(errno));
	for (int i = 0; i < n; i++) {
		if (e[i]->d_name[0] != '.') k += (size_t)snprintf(all + k, sizeof all - k, "|%s", e[i]->d_name);
		free(e[i]);
	}
	if (n >= 0) free(e);
	return all;
}

static void list_is(const disc_t *d, const char *sub, const char *want)
{
	const char *got = names(d, sub);
	CHECK(!strcmp(got, want), "%s lists as \"%s\", want \"%s\"", in(d, sub), got, want);
}

static void is(const disc_t *d, const char *name, mode_t mode, unsigned nlink, unsigned uid, unsigned gid, long size)
{
	struct stat st;
	if (lstat(in(d, name), &st)) { FAIL("%s: %s", in(d, name), strerror(errno)); return; }
	CHECK(st.st_mode == mode && st.st_nlink == nlink && st.st_uid == uid && st.st_gid == gid && (size < 0 || st.st_size == size),
	      "%s: mode %o links %lu owner %u:%u size %lld, want %o %u %u:%u %ld", in(d, name), st.st_mode, (unsigned long)st.st_nlink,
	      st.st_uid, st.st_gid, (long long)st.st_size, mode, nlink, uid, gid, size);
}

static void link_is(const disc_t *d, const char *name, const char *want)
{
	char b[256];
	ssize_t n = readlink(in(d, name), b, sizeof b - 1);
	b[n < 0 ? 0 : n] = '\0';
	CHECK(!strcmp(b, want), "%s leads to \"%s\", want \"%s\"", in(d, name), b, want);
}

/* does /proc/mounts show the option of the disc's mount? */
static void shows(const disc_t *d, const char *opt)
{
	static char all[65536];
	char key[200], o2[80];
	ssize_t n = slurp("/proc/self/mounts", all, sizeof all - 1);
	all[n < 0 ? 0 : n] = '\0';
	snprintf(key, sizeof key, " %s iso9660 ", d->mp);
	snprintf(o2, sizeof o2, ",%s", opt);
	char *l = strstr(all, key), *e = l ? strchr(l, '\n') : NULL;
	if (e) *e = '\0';
	char *at = l ? strstr(l, o2) : NULL;
	CHECK(at && (at[strlen(o2)] == ',' || at[strlen(o2)] == ' '), "/proc/mounts does not show %s: %s", opt, l ? l : "(no such mount)");
}

/* ── what is asked of each ─────────────────────────────────────── */

static void case_rock(const disc_t *d)
{
	struct stat st;
	static char big[SEC + 64];
	if (disc_mount(d, NULL)) return;
	list_is(d, "", "|" LONG_A LONG_B "|big|last|link|pipe|root link|rr_moved|sub|zero");
	is(d, LONG_A LONG_B, 0100640, 2, 1000, 1001, (long)strlen(HELLO));
	CHECK(!stat(in(d, LONG_A LONG_B), &st) && st.st_mtime == 1000000000, "mtime %lld, want 1000000000", (long long)st.st_mtime);
	is(d, "last", 0100444, 1, 0, 0, (long)strlen(HELLO));
	is(d, ".", 040755, 4, 0, 0, SEC);
	CHECK(!stat(in(d, "."), &st) && st.st_mtime == 946684800, "the root's mtime %lld, want 2000-01-01", (long long)st.st_mtime);
	CHECK(!stat(in(d, "last"), &st) && st.st_mtime == 946684800, "mtime %lld, want 2000-01-01", (long long)st.st_mtime);
	is(d, "sub", 040750, 3, 5, 6, SEC);
	is(d, "pipe", 010644, 1, 0, 0, 0);
	is(d, "zero", 020666, 1, 0, 0, 0);
	CHECK(!lstat(in(d, "zero"), &st) && st.st_rdev == makedev(1, 5), "zero is %u:%u, want 1:5", major(st.st_rdev), minor(st.st_rdev));
	link_is(d, "link", "sub/.././sub/inside");
	link_is(d, "root link", "/etc");
	holds(d, LONG_A LONG_B, HELLO);
	holds(d, "link", "moved\n");

	ssize_t n = slurp(in(d, "big"), big, sizeof big);
	is(d, "big", 0100755, 1, 0, 0, SEC + (long)strlen(TAIL));
	CHECK(n == SEC + (ssize_t)strlen(TAIL) && (uint8_t)big[SEC - 1] == (uint8_t)((SEC - 1) * 7) && !memcmp(big + SEC, TAIL, strlen(TAIL)),
	      "big: %zd bytes, or not its two extents", n);

	list_is(d, "sub", "|Deep Place|inside");
	list_is(d, "rr_moved", "");
	is(d, "sub/Deep Place", 040711, 2, 7, 8, SEC);
	list_is(d, "sub/Deep Place", "|found");
	holds(d, "sub/Deep Place/found", "moved\n");
	CHECK(access(in(d, "ALONGNAM.TXT"), F_OK) && errno == ENOENT, "the plain name of a Rock Ridge file is there too");
	CHECK(open(in(d, "new"), O_CREAT | O_WRONLY, 0600) < 0 && errno == EROFS, "a new file: %s, want EROFS", strerror(errno));
	CHECK(open(in(d, "last"), O_WRONLY) < 0 && errno == EROFS, "open for writing: %s, want EROFS", strerror(errno));
	shows(d, "nojoliet");
	shows(d, "blocksize=2048");
	disc_umount(d);
}

static void case_options(const disc_t *d)
{
	CHECK(mount(d->dev, d->mp, "iso9660", 0, NULL) && errno == EACCES, "mounted for writing: %s, want EACCES", strerror(errno));
	CHECK(mount(d->dev, d->mp, "iso9660", MS_RDONLY, "nosuchthing") && errno == EINVAL, "an unknown option: %s, want EINVAL", strerror(errno));
	CHECK(mount(d->dev, d->mp, "iso9660", MS_RDONLY, "uid=abc") && errno == EINVAL, "uid=abc: %s, want EINVAL", strerror(errno));
	if (!disc_mount(d, "uid=1234,gid=77")) {
		is(d, "sub", 040750, 3, 1234, 77, SEC);
		is(d, "last", 0100444, 1, 1234, 77, (long)strlen(HELLO));
		shows(d, "uid=1234");
		shows(d, "gid=77");
		disc_umount(d);
	}
	if (!disc_mount(d, "norock,mode=0640,dmode=0750,uid=9")) {
		list_is(d, "", "|alongnam.txt|big|last|link|pipe|rootlink|rr_moved|sub|zero");
		is(d, "alongnam.txt", 0100640, 1, 9, 0, (long)strlen(HELLO));
		is(d, "sub", 040750, 1, 9, 0, SEC);
		holds(d, "alongnam.txt", HELLO);
		shows(d, "norock");
		shows(d, "dmode=750");
		shows(d, "fmode=640");
		disc_umount(d);
	}
	if (!disc_mount(d, "overriderockperm,mode=0600,dmode=0700")) {
		is(d, "last", 0100600, 1, 0, 0, (long)strlen(HELLO));
		is(d, "sub", 040700, 3, 5, 6, SEC);
		disc_umount(d);
	}
}

#define UNAME "Some N\xC3\xA4me\xE5\x90\x8D\xF0\x9F\x98\x80.txt"
static void case_joliet(const disc_t *d)
{
	if (!disc_mount(d, "utf8")) {
		list_is(d, "", "|Mixed|" UNAME);
		is(d, UNAME, 0100555, 1, 0, 0, (long)strlen(HELLO));
		holds(d, UNAME, HELLO);
		CHECK(!access(in(d, "mIXED"), F_OK), "a Joliet name in another case: %s", strerror(errno));
		shows(d, "norock");
		disc_umount(d);
	}
	if (!disc_mount(d, "nojoliet")) {
		list_is(d, "", "|somename.txt");
		holds(d, "somename.txt", HELLO);
		CHECK(access(in(d, "SOMENAME.TXT"), F_OK) && errno == ENOENT, "a plain name in another case is found");
		disc_umount(d);
	}
}

static void case_plain(const disc_t *d)
{
	struct stat st;
	if (disc_mount(d, NULL)) return;
	list_is(d, "", "|noext|readme.txt|two.b.2");
	CHECK(!stat(in(d, "."), &st) && st.st_mtime == 946684800, "the root's mtime %lld, want 2000-01-01", (long long)st.st_mtime);
	holds(d, "readme.txt", HELLO);
	CHECK(access(in(d, "README.TXT"), F_OK) && errno == ENOENT, "a plain name in another case is found");
	disc_umount(d);
}

/* two at once, and a file that outlives its mount */
static void case_together(const disc_t *a, const disc_t *b)
{
	char buf[64] = { 0 };
	if (disc_mount(a, NULL)) return;
	if (disc_mount(b, NULL)) { disc_umount(a); return; }
	holds(a, "last", HELLO);
	holds(b, "readme.txt", HELLO);
	list_is(a, "sub", "|Deep Place|inside");
	int f = open(in(a, "last"), O_RDONLY);
	CHECK(umount(a->mp) && errno == EBUSY, "umount with a file open: %s, want EBUSY", strerror(errno));
	CHECK(!umount2(a->mp, MNT_DETACH), "umount -l: %s", strerror(errno));
	ssize_t n = f >= 0 ? read(f, buf, sizeof buf) : -1;
	CHECK(n == (ssize_t)strlen(HELLO) && !memcmp(buf, HELLO, (size_t)n), "a file open over umount -l reads %zd bytes", n);
	if (f >= 0) close(f);
	disc_umount(b);
}

/* entries that lead off the disc: what is sound beside them is there, and all of it ends */
static void case_broken(const disc_t *d)
{
	struct stat st;
	char b[256];
	if (disc_mount(d, NULL)) return;
	DIR *h = opendir(d->mp);
	int last = 0, n = 0;
	for (struct dirent *e; h && n < 1000 && (e = readdir(h)); n++) last |= !strcmp(e->d_name, "last");
	if (h) closedir(h);
	CHECK(n < 1000, "a listing that does not end");
	CHECK(last, "a sound file is not listed among broken ones");
	holds(d, "last", HELLO);
	if (readlink(in(d, "link"), b, sizeof b) == (ssize_t)sizeof b) FAIL("a link takes its text from beyond its entry");
	for (int i = 0; i < 20; i++) {
		static char old[4090];   /* what lay in the kernel's buffers for paths */
		int f = open("/proc/sys/vm/drop_caches", O_WRONLY);
		if (f >= 0) { if (write(f, "3", 1) != 1) FAIL("drop_caches: %s", strerror(errno)); close(f); }
		memset(old, 'Z', sizeof old - 1);
		for (size_t k = 0; k < sizeof old - 1; k += 200) old[k] = '/';
		for (int k = 0; k < 64; k++) (void)!stat(old, &st);
		ssize_t k = readlink(in(d, i & 1 ? "none" : "cut"), b, sizeof b);
		if (k > (i & 1 ? 0 : 6)) { FAIL("a link cut off by the disc's end has %zd bytes of text", k); break; }
	}
	CHECK(stat(in(d, "sub/Deep Place/found"), &st), "a directory from beyond the disc's end");
	disc_umount(d);
}

int main(int argc, char **argv)
{
	disc_t rock, joliet, plain, broken;
	if (argc > 1) dir = argv[1];
	int ok = !disc_open(&rock, "rock", disc_rock(0));
	ok &= !disc_open(&joliet, "joliet", disc_joliet());
	ok &= !disc_open(&plain, "plain", disc_plain());
	ok &= !disc_open(&broken, "broken", disc_rock(1));
	if (ok) {
		case_rock(&rock);
		case_options(&rock);
		case_joliet(&joliet);
		case_plain(&plain);
		case_together(&rock, &plain);
		case_broken(&broken);
	}
	disc_close(&rock);
	disc_close(&joliet);
	disc_close(&plain);
	disc_close(&broken);
	printf(fails ? "FAILED %d\n" : "OK\n", fails);
	return fails != 0;
}
