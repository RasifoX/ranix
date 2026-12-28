/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Mapped disks through /dev/mapper/control (linux/dm-ioctl.h, dmsetup(8)): the
 * control device's answers, linear and striped maps over two loop devices with
 * every sector where the table says, error and zero, a table changed while the
 * disk is suspended and while it is written, removal while open, what /dev, /sys
 * and /proc show, and requests that are wrong in every field. Prints OK or FAIL
 * lines; the same on Linux with the loop and dm-mod modules. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/dm-ioctl.h>
#include <linux/fs.h>
#include <linux/loop.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef BLKZEROOUT
#define BLKZEROOUT _IO(0x12, 127)
#endif
#define SECTORS 4096              /* of each of the two disks below */
#define BUF     32768

static int fails, ctl;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf(" (errno %d)\n", errno); fails++; } } while (0)

static char req[BUF] __attribute__((aligned(8)));
static struct dm_ioctl *const h = (void *)req;
static char *const data = req + sizeof *h;
static uint32_t used;

static void begin(const char *name)
{
	memset(req, 0, sizeof req);
	h->version[0] = 4;
	h->data_size = sizeof req;
	h->data_start = sizeof *h;
	if (name) strcpy(h->name, name);
	used = 0;
}

static void line(uint64_t start, uint64_t len, const char *type, const char *args)
{
	struct dm_target_spec *t = (void *)(data + used);
	t->sector_start = start;
	t->length = len;
	strcpy(t->target_type, type);
	strcpy((char *)(t + 1), args);
	t->next = (sizeof *t + strlen(args) + 1 + 7) & ~7u;
	used += t->next;
	h->target_count++;
}

/* 0 or the errno */
static int ask(unsigned long cmd) { errno = 0; return ioctl(ctl, cmd, req) ? errno : 0; }

static int simple(const char *name, unsigned long cmd, unsigned flags)
{
	begin(name);
	h->flags = flags;
	return ask(cmd);
}

/* udev may hold a node open for a moment */
static int drop(const char *name)
{
	int e = 0;
	for (int i = 0; i < 200; i++) {
		if ((e = simple(name, DM_DEV_REMOVE, 0)) != EBUSY) return e;
		usleep(10000);
	}
	return e;
}

static int map1(const char *name, uint64_t len, const char *type, const char *args)
{
	begin(name);
	line(0, len, type, args);
	return ask(DM_TABLE_LOAD);
}

/* name, made with one line and resumed: its minor, or -errno */
static int quick(const char *name, uint64_t len, const char *type, const char *args)
{
	int e = simple(name, DM_DEV_CREATE, 0);
	if (!e && (e = map1(name, len, type, args))) simple(name, DM_DEV_REMOVE, 0);
	if (!e) e = simple(name, DM_DEV_SUSPEND, 0);
	return e ? -e : (int)minor(h->dev);
}

static int open_dm(int m, int flags)
{
	char p[32];
	snprintf(p, sizeof p, "/dev/dm-%d", m);
	return open(p, flags);
}

static int has_line(const char *file, const char *want)
{
	static char b[16384];
	int fd = open(file, O_RDONLY);
	size_t n = 0;
	ssize_t r;
	if (fd < 0) return 0;
	while (n < sizeof b - 1 && (r = read(fd, b + n, sizeof b - 1 - n)) > 0) n += (size_t)r;
	close(fd);
	b[n] = 0;
	return strstr(b, want) != NULL;
}

static int file_is(const char *p, const char *want)
{
	char b[128] = "";
	int fd = open(p, O_RDONLY);
	if (fd < 0) return 0;
	ssize_t r = read(fd, b, sizeof b - 1);
	close(fd);
	return r >= 0 && !strcmp(b, want);
}

static int  img[2], loopfd[2];
static char lname[2][32], ldev[2][24];

static int setup(void)
{
	int lc = open("/dev/loop-control", O_RDWR);
	for (int i = 0; i < 2; i++) {
		char f[32];
		struct stat st;
		snprintf(f, sizeof f, "/tmp/mapdisk.%d", i);
		img[i] = open(f, O_CREAT | O_RDWR | O_TRUNC, 0600);
		int n = ioctl(lc, LOOP_CTL_GET_FREE);
		if (img[i] < 0 || ftruncate(img[i], SECTORS * 512) || n < 0) return -1;
		snprintf(lname[i], sizeof lname[i], "/dev/loop%d", n);
		loopfd[i] = open(lname[i], O_RDWR);
		if (loopfd[i] < 0 || ioctl(loopfd[i], LOOP_SET_FD, img[i]) || fstat(loopfd[i], &st)) return -1;
		snprintf(ldev[i], sizeof ldev[i], "%u:%u", major(st.st_rdev), minor(st.st_rdev));
	}
	close(lc);
	return 0;
}

static void fill(unsigned char *b, uint32_t first, int n)
{
	for (int s = 0; s < n; s++)
		for (int i = 0; i < 128; i++) ((uint32_t *)(void *)(b + s * 512))[i] = (first + (uint32_t)s) * 131 + (uint32_t)i;
}

/* does sector at of disk i hold what fill gave number no */
static int holds(int i, uint64_t at, uint32_t no)
{
	unsigned char a[512] __attribute__((aligned(8))), b[512] __attribute__((aligned(8)));
	fill(a, no, 1);
	return pread(img[i], b, 512, (off_t)at * 512) == 512 && !memcmp(a, b, 512);
}

static void control(void)
{
	struct stat st;
	CHECK(fstat(ctl, &st) == 0 && S_ISCHR(st.st_mode) && major(st.st_rdev) == 10, "control node");
	CHECK(has_line("/proc/misc", " device-mapper\n"), "/proc/misc");
	CHECK(has_line("/proc/devices", "Block devices:\n") && has_line("/proc/devices", " device-mapper\n") &&
	      has_line("/proc/devices", "Character devices:\n") && has_line("/proc/devices", " 10 misc\n") &&
	      has_line("/proc/devices", "  7 loop\n"), "/proc/devices");
	CHECK(simple(NULL, DM_VERSION, 0) == 0 && h->version[0] == 4, "version");
	begin(NULL);
	h->version[0] = 3;
	CHECK(ask(DM_VERSION) == EINVAL && h->version[0] == 4, "another major version");
	CHECK(simple(NULL, DM_LIST_VERSIONS, 0) == 0, "target versions");
	int linear = 0, striped = 0;
	for (struct dm_target_versions *v = (void *)(req + h->data_start);; v = (void *)((char *)v + v->next)) {
		linear |= !strcmp(v->name, "linear");
		striped |= !strcmp(v->name, "striped");
		if (!v->next) break;
	}
	CHECK(linear && striped, "linear and striped are listed");
	begin(NULL);
	h->data_size = 100;
	CHECK(ask(DM_LIST_DEVICES) == EINVAL, "a buffer below the header");
	begin(NULL);
	h->data_size = 1u << 30;
	CHECK(ask(DM_LIST_DEVICES) == ENOMEM, "a buffer of 1 GiB");
	CHECK(ioctl(ctl, DM_VERSION, 8) == -1 && errno == EFAULT, "a bad pointer");
	CHECK(ask(_IOWR(DM_IOCTL, 200, struct dm_ioctl)) == ENOTTY, "an unknown command");
}

static void names(void)
{
	CHECK(simple(NULL, DM_DEV_CREATE, 0) == EINVAL, "create without a name");
	CHECK(simple("a/b", DM_DEV_CREATE, 0) == EINVAL, "create with a slash");
	CHECK(simple("md-none", DM_DEV_STATUS, 0) == ENXIO, "status of none");
	begin("md-n");
	strcpy(h->uuid, "MD-uuid");
	CHECK(ask(DM_DEV_CREATE) == 0, "create");
	int m = (int)minor(h->dev);
	CHECK(open_dm(m, O_RDONLY) < 0, "no node before a table");
	CHECK(simple("md-n", DM_DEV_CREATE, 0) == EBUSY, "the name twice");
	begin("md-other");
	strcpy(h->uuid, "MD-uuid");
	CHECK(ask(DM_DEV_CREATE) == EBUSY, "the uuid twice");
	begin(NULL);
	strcpy(h->uuid, "MD-uuid");
	CHECK(ask(DM_DEV_STATUS) == 0 && !strcmp(h->name, "md-n"), "found by uuid");
	begin("md-n");
	strcpy(data, "md-m");
	CHECK(ask(DM_DEV_RENAME) == 0, "rename");
	begin("md-m");
	strcpy(data, "x/y");
	CHECK(ask(DM_DEV_RENAME) == EINVAL, "rename to a path");
	CHECK(simple("md-n", DM_DEV_STATUS, 0) == ENXIO && simple("md-m", DM_DEV_STATUS, 0) == 0, "the new name only");
	CHECK(drop("md-m") == 0 && simple("md-m", DM_DEV_STATUS, 0) == ENXIO, "remove");
}

static void bad_tables(void)
{
	char a[64];
	CHECK(simple("md-b", DM_DEV_CREATE, 0) == 0, "create b");
	snprintf(a, sizeof a, "%s 0", ldev[0]);
	begin("md-b");
	CHECK(ask(DM_TABLE_LOAD) == EINVAL, "no lines");
	CHECK(map1("md-b", 8, "no-such-kind", "") == EINVAL, "unknown target");
	CHECK(map1("md-b", 8, "linear", "") == EINVAL, "linear without arguments");
	CHECK(map1("md-b", SECTORS + 8, "linear", a) == EINVAL, "past the end of the disk");
	CHECK(map1("md-b", 0, "linear", a) == EINVAL, "a line of no length");
	CHECK(map1("md-b", 8, "linear", "/dev/no-such-disk 0") == ENOENT, "a disk that is not there");
	CHECK(map1("md-b", 8, "linear", "/tmp/mapdisk.0 0") == ENOTBLK, "a file for a disk");
	snprintf(a, sizeof a, "%s 18446744073709551608", ldev[0]);
	CHECK(map1("md-b", 16, "linear", a) == EINVAL, "a start that wraps");
	snprintf(a, sizeof a, "2 16 %s 0 %s 0", ldev[0], ldev[1]);
	CHECK(map1("md-b", 33, "striped", a) == EINVAL, "a length the stripes do not divide");
	snprintf(a, sizeof a, "%s 0", ldev[0]);
	begin("md-b");
	line(0, 8, "linear", a);
	line(16, 8, "linear", a);
	CHECK(ask(DM_TABLE_LOAD) == EINVAL, "a gap");
	begin("md-b");
	line(0, 8, "linear", a);
	h->target_count = 2;
	((struct dm_target_spec *)(void *)data)->next = 1 << 30;
	CHECK(ask(DM_TABLE_LOAD) == EINVAL, "the next line outside");
	begin("md-b");
	line(0, 8, "linear", a);
	h->data_size = sizeof *h + sizeof(struct dm_target_spec) + 3;
	CHECK(ask(DM_TABLE_LOAD) == EINVAL, "arguments without an end");
	begin("md-b");
	line(0, 8, "linear", a);
	h->data_start = 0xfffffff0u;
	CHECK(ask(DM_TABLE_LOAD) == EINVAL, "data outside the buffer");
	CHECK(simple("md-b", DM_DEV_SUSPEND, 0) == EINVAL || simple("md-b", DM_DEV_STATUS, 0) == 0, "still there");
	CHECK(drop("md-b") == 0, "remove b");
}

static void linear_striped(void)
{
	static unsigned char w[256 * 512] __attribute__((aligned(4096))), r[256 * 512] __attribute__((aligned(4096)));
	char a[96], p[96];
	struct stat st;
	uint64_t size = 0;
	/* 200 sectors of the first from 100 on, then 300 of the second from 40 on */
	CHECK(simple("md-l", DM_DEV_CREATE, 0) == 0, "create l");
	begin("md-l");
	snprintf(a, sizeof a, "%s 100", ldev[0]);
	line(0, 200, "linear", a);
	snprintf(a, sizeof a, "%s 40", lname[1]);
	line(200, 300, "linear", a);
	line(500, 4, "error", "");
	line(504, 8, "zero", "");
	CHECK(ask(DM_TABLE_LOAD) == 0, "load");
	CHECK(simple("md-l", DM_DEV_SUSPEND, 0) == 0 && (h->flags & DM_ACTIVE_PRESENT_FLAG), "resume");
	int m = (int)minor(h->dev), fd = open_dm(m, O_RDWR);
	CHECK(fd >= 0 && fstat(fd, &st) == 0 && S_ISBLK(st.st_mode) && st.st_rdev == makedev(major(h->dev), m), "node");
	CHECK(ioctl(fd, BLKGETSIZE64, &size) == 0 && size == 512 * 512, "size %llu", (unsigned long long)size);
	fill(w, 7000, 256);
	CHECK(pwrite(fd, w, 256 * 512, 72 * 512) == 256 * 512 && fsync(fd) == 0, "a write over the seam");
	CHECK(pread(fd, r, 256 * 512, 72 * 512) == 256 * 512 && !memcmp(w, r, sizeof w), "reads back");
	int ok = 1;
	for (uint32_t s = 72; s < 328; s++) ok &= s < 200 ? holds(0, 100 + s, 7000 + s - 72) : holds(1, 40 + s - 200, 7000 + s - 72);
	CHECK(ok, "each sector is where the table says");
	int d = open_dm(m, O_RDWR | O_DIRECT);
	CHECK(d >= 0 && pread(d, r, 512, 500 * 512) == -1 && errno == EIO, "the error target");
	memset(r, 1, 512);
	CHECK(pread(d, r, 512, 505 * 512) == 512 && !r[0] && !r[511], "the zero target");
	close(d);

	uint64_t z[2] = { 80 * 512, 4096 };
	CHECK(ioctl(fd, BLKZEROOUT, z) == 0 && fsync(fd) == 0, "BLKZEROOUT");
	memset(r, 1, 4096);
	CHECK(pread(img[0], r, 4096, 180 * 512) == 4096 && !r[0] && !memcmp(r, r + 1, 4095), "zeroed below");
	CHECK(holds(0, 179, 7007) && holds(0, 188, 7016), "and nothing beside it");
	z[1] = 100;
	CHECK(ioctl(fd, BLKZEROOUT, z) == -1 && errno == EINVAL, "BLKZEROOUT of a part of a sector");
	z[0] = 511 * 512; z[1] = 1024;
	CHECK(ioctl(fd, BLKZEROOUT, z) == -1 && errno == EINVAL, "BLKZEROOUT past the end");
	z[1] = 0;
	CHECK(ioctl(fd, BLKZEROOUT, z) == -1 && errno == EINVAL, "BLKZEROOUT of nothing");
	d = open_dm(m, O_RDONLY);
	z[1] = 512;
	CHECK(ioctl(d, BLKZEROOUT, z) == -1 && errno == EBADF, "BLKZEROOUT by a reader");
	close(d);

	snprintf(p, sizeof p, "/sys/block/dm-%d/dm/name", m);
	CHECK(file_is(p, "md-l\n"), "sysfs dm/name");
	snprintf(p, sizeof p, "/sys/block/dm-%d/size", m);
	CHECK(file_is(p, "512\n"), "sysfs size");
	snprintf(p, sizeof p, "/sys/block/dm-%d/slaves/%s", m, lname[1] + 5);
	CHECK(lstat(p, &st) == 0 && S_ISLNK(st.st_mode) && stat(p, &st) == 0, "sysfs slaves");
	snprintf(p, sizeof p, "/sys/block/%s/holders/dm-%d", lname[0] + 5, m);
	CHECK(lstat(p, &st) == 0 && S_ISLNK(st.st_mode) && stat(p, &st) == 0, "sysfs holders");
	int x = open(lname[0], O_RDWR | O_EXCL);
	CHECK(x < 0 && errno == EBUSY, "a disk in use is not given exclusively");
	if (x >= 0) close(x);

	begin("md-l");
	h->flags = DM_STATUS_TABLE_FLAG;
	CHECK(ask(DM_TABLE_STATUS) == 0 && h->target_count == 4, "table");
	struct dm_target_spec *t = (void *)(req + h->data_start);
	snprintf(a, sizeof a, "%s 100", ldev[0]);
	CHECK(t->length == 200 && !strcmp(t->target_type, "linear") && !strcmp((char *)(t + 1), a), "its first line");
	begin("md-l");
	h->data_size = sizeof *h + 48;
	h->flags = DM_STATUS_TABLE_FLAG;
	CHECK(ask(DM_TABLE_STATUS) == 0 && (h->flags & DM_BUFFER_FULL_FLAG), "a buffer too small says so");
	CHECK(simple("md-l", DM_TABLE_DEPS, 0) == 0 && ((struct dm_target_deps *)(void *)(req + h->data_start))->count == 2, "deps");

	/* a disk on this one; and never on itself */
	snprintf(a, sizeof a, "/dev/dm-%d 150", m);
	int m2 = quick("md-top", 100, "linear", a), t2 = open_dm(m2, O_RDWR);
	fill(w, 90, 100);
	CHECK(m2 >= 0 && pwrite(t2, w, 51200, 0) == 51200 && fsync(t2) == 0 && holds(0, 299, 139) && holds(1, 40, 140), "a map on a map");
	snprintf(a, sizeof a, "/dev/dm-%d 0", m2);
	CHECK(map1("md-top", 8, "linear", a) == EINVAL, "on itself");
	map1("md-l", 8, "linear", a);       /* a ring: Linux takes the table, and only that */
	simple("md-l", DM_TABLE_CLEAR, 0);
	close(t2);
	CHECK(drop("md-top") == 0, "remove the top");

	/* open: stays, or goes at the last close when asked to */
	CHECK(simple("md-l", DM_DEV_REMOVE, 0) == EBUSY && pread(fd, r, 512, 0) == 512, "not removed while open");
	CHECK(simple("md-l", DM_DEV_REMOVE, DM_DEFERRED_REMOVE) == 0 && (h->flags & DM_DEFERRED_REMOVE), "a deferred remove");
	CHECK(pread(fd, r, 512, 0) == 512, "still works");
	close(fd);
	int e = 0;
	for (int i = 0; i < 200 && (e = simple("md-l", DM_DEV_STATUS, 0)) == 0; i++) usleep(10000);
	CHECK(e == ENXIO, "gone after the last close");
	snprintf(p, sizeof p, "/dev/dm-%d", m);
	for (int i = 0; i < 200 && stat(p, &st) == 0; i++) usleep(10000);
	CHECK(stat(p, &st) == -1 && errno == ENOENT, "its node too");
	snprintf(p, sizeof p, "/sys/block/dm-%d", m);
	CHECK(stat(p, &st) == -1 && errno == ENOENT, "and its sysfs directory");

	snprintf(a, sizeof a, "2 16 %s 1000 %s 2000", ldev[0], ldev[1]);
	m = quick("md-s", 256, "striped", a);
	fd = open_dm(m, O_RDWR);
	fill(w, 500, 256);
	CHECK(m >= 0 && pwrite(fd, w, sizeof w, 0) == sizeof w && fsync(fd) == 0, "striped write %d", m);
	ok = 1;
	for (uint32_t s = 0; s < 256; s++) {
		uint32_t c = s / 16;
		ok &= holds((int)(c & 1), (c & 1 ? 2000 : 1000) + (uint64_t)c / 2 * 16 + s % 16, 500 + s);
	}
	CHECK(ok, "stripes in turn");
	CHECK(pread(fd, r, sizeof r, 0) == sizeof r && !memcmp(w, r, sizeof w), "striped read");
	close(fd);
	CHECK(drop("md-s") == 0, "remove s");
}

static void swapped(void)
{
	static unsigned char w[4096] __attribute__((aligned(4096)));
	char a[2][64];
	for (int i = 0; i < 2; i++) snprintf(a[i], sizeof a[i], "%s 3000", ldev[i]);
	int m = quick("md-w", 1024, "linear", a[0]), fd = open_dm(m, O_RDWR | O_DIRECT), s, st;
	CHECK(fd >= 0, "swap: open %d", m);
	if (fd < 0) return;
	/* a write to a suspended disk waits, and goes where the new table says */
	CHECK(simple("md-w", DM_DEV_SUSPEND, DM_SUSPEND_FLAG) == 0 && (h->flags & DM_SUSPEND_FLAG), "suspend");
	pid_t c = fork();
	if (!c) { fill(w, 42, 8); _exit(pwrite(fd, w, 4096, 0) == 4096 ? 0 : 1); }
	usleep(200000);
	CHECK(waitpid(c, &s, WNOHANG) == 0, "the write waits");
	CHECK(map1("md-w", 1024, "linear", a[1]) == 0 && simple("md-w", DM_DEV_SUSPEND, 0) == 0, "swap and resume");
	CHECK(waitpid(c, &s, 0) == c && s == 0 && holds(1, 3000, 42) && !holds(0, 3000, 42), "the write is in the new place");

	/* tables changed under a writer: every write is whole on one disk or the other */
	int pfd[2];
	if (pipe(pfd)) return;
	c = fork();
	if (!c) {
		close(pfd[0]);
		uint32_t n = 0;
		int bad = 0;
		time_t end = time(NULL) + 3;
		while (!bad && time(NULL) < end) {
			fill(w, 100000 + n, 8);
			bad = pwrite(fd, w, 4096, (off_t)(n % 128) * 4096) != 4096 || write(pfd[1], &n, sizeof n) != sizeof n;
			n++;
		}
		_exit(bad);
	}
	close(pfd[1]);
	int swaps = 0, bad = 0;
	uint32_t n, last[128];
	memset(last, 0xff, sizeof last);
	fcntl(pfd[0], F_SETFL, O_NONBLOCK);
	for (;;) {
		ssize_t r;
		while ((r = read(pfd[0], &n, sizeof n)) == sizeof n) last[n % 128] = n;
		if (r == 0) break;
		bad |= map1("md-w", 1024, "linear", a[swaps & 1]) || simple("md-w", DM_DEV_SUSPEND, 0);
		swaps++;
	}
	CHECK(waitpid(c, &st, 0) == c && st == 0, "the writer saw no error");
	CHECK(!bad && swaps > 5, "%d tables changed", swaps);
	fsync(fd);
	int ok = 1;
	for (int b = 0; b < 128; b++)
		for (int k = 0; k < 8 && last[b] != ~0u; k++)
			ok &= holds(0, 3000 + (uint64_t)b * 8 + k, 100000 + last[b] + k) || holds(1, 3000 + (uint64_t)b * 8 + k, 100000 + last[b] + k);
	CHECK(ok, "no write was lost");
	close(fd);

	/* an event ends a wait */
	CHECK(simple("md-w", DM_DEV_STATUS, 0) == 0, "status");
	uint32_t ev = h->event_nr;
	c = fork();
	if (!c) { begin("md-w"); h->event_nr = ev; _exit(ask(DM_DEV_WAIT)); }
	usleep(100000);
	begin("md-w");
	strcpy(data, "md-v");
	CHECK(ask(DM_DEV_RENAME) == 0, "rename v");
	CHECK(waitpid(c, &s, 0) == c && s == 0, "the wait ended");
	struct pollfd pf = { ctl, POLLIN, 0 };
	CHECK(poll(&pf, 1, 0) == 1 && simple(NULL, DM_DEV_ARM_POLL, 0) == 0 && poll(&pf, 1, 0) == 0, "poll");
	CHECK(drop("md-v") == 0, "remove v");
}

static uint32_t rnd(void)
{
	static uint32_t x = 12345;
	x ^= x << 13;
	x ^= x >> 17;
	return x ^= x << 5;
}

/* Requests with any value in any field: an answer or an error for each. With a
 * disk there to be found by some, and a table worth breaking. */
static void odd_requests(int user)
{
	static const uint32_t odd[] = { 0, 1, 7, 304, 305, 311, 312, 313, 352, 4096, BUF, 0x7fffffff, 0x80000000, 0xfffffff0, 0xffffffff };
	char a[64];
	int let = 0;
	snprintf(a, sizeof a, "%s 0", ldev[0]);
	for (int i = 0; i < 6000; i++) {
		unsigned nr = (unsigned)(i % 20);
		if (nr == 8) continue;          /* DM_DEV_WAIT may have to wait */
		begin(rnd() & 1 ? "md-odd" : NULL);
		line(0, rnd() % 64, rnd() & 1 ? "linear" : "striped", a);
		if (rnd() & 1) line(rnd() % 64, rnd() % 64, "zero", "");
		for (int k = (int)(rnd() % 4); k > 0; k--) {
			uint32_t v = odd[rnd() % (sizeof odd / sizeof odd[0])];
			switch (rnd() % 9) {
			case 0: h->data_size = v <= BUF || v > 0x7ffffff0 ? v : BUF; break;
			case 1: h->data_start = v; break;
			case 2: h->target_count = v; break;
			case 3: h->flags = rnd(); break;
			case 4: h->dev = ((uint64_t)rnd() << 32) | v; break;
			case 5: ((struct dm_target_spec *)(void *)data)->next = v; break;
			case 6: ((struct dm_target_spec *)(void *)data)->length = ((uint64_t)v << 32) | rnd(); break;
			case 7: memset(data + 24, 'x', 16 + rnd() % 400); break;
			case 8: memset(h->name, 'n', 128 + (rnd() & 1 ? 129 : 0)); break;
			}
		}
		int e = ask(_IOWR(DM_IOCTL, nr, struct dm_ioctl));
		if (user && e != EACCES && e != EFAULT) let++;
		if (!user && nr == 1) simple("md-odd", DM_DEV_CREATE, 0);
	}
	CHECK(!let, "%d requests of a user were let through", let);
}

int main(void)
{
	ctl = open("/dev/mapper/control", O_RDWR);
	if (ctl < 0 || simple(NULL, DM_VERSION, 0)) { printf("FAIL no device mapper: %s\n", strerror(errno)); return 1; }
	if (setup()) { printf("FAIL loop devices: %s\n", strerror(errno)); return 1; }
	control();
	names();
	bad_tables();
	linear_striped();
	swapped();
	pid_t c = fork();
	int s = -1;
	if (!c) {
		fails = 0;
		if (setgid(1000) || setuid(1000)) _exit(1);
		odd_requests(1);
		_exit(fails != 0);
	}
	CHECK(waitpid(c, &s, 0) == c && s == 0, "a user's requests");
	odd_requests(0);
	simple("md-odd", DM_DEV_SUSPEND, 0);
	drop("md-odd");
	simple(NULL, DM_REMOVE_ALL, 0);
	CHECK(simple(NULL, DM_LIST_DEVICES, 0) == 0 && !((struct dm_name_list *)(void *)(req + h->data_start))->dev, "none left");
	int x = open(lname[0], O_RDWR | O_EXCL);
	CHECK(x >= 0, "the disks below are free again");
	close(x);
	for (int i = 0; i < 2; i++) {
		ioctl(loopfd[i], LOOP_CLR_FD, 0);
		close(loopfd[i]);
	}
	unlink("/tmp/mapdisk.0");
	unlink("/tmp/mapdisk.1");
	if (!fails) puts("OK");
	return fails != 0;
}
