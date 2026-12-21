/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A disk command that times out is retried after a link reset, as Linux's
 * SCSI and libata error handling do, and only a command that keeps failing
 * reaches the reader, as EIO; never as zeros. Under heavy host load a Debian
 * guest logged "ahci: timeout", then systemd ran a page of zeros (rip 0) and
 * the kernel panicked.
 * Needs an ext4 disk mounted at /mnt (mini.sh DISK=64M) and its
 * /sys/block/DISK/io-timeout-fail (the next N commands time out). Checks:
 *  - two timeouts in a row: the read still returns the file's bytes;
 *  - every command timing out: read(2) fails with EIO, a mapping gives
 *    SIGBUS when touched (or, where mmap copies the file in, fails with EIO),
 *    and a file whose extent index cannot be read is an error too, not a hole;
 *  - after the link resets the disk works again.
 * Root. FAIL lines, then OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <unistd.h>

#define BS 4096
static char KNOB[96], DEV[64];   /* /mnt's disk, from /proc/mounts */

static int fail;
static void check(const char *n, int ok)
{
	if (!ok) { printf("  FAIL: %s\n", n); fail = 1; }
}

static int knob(int n)
{
	int fd = open(KNOB, O_WRONLY);
	if (fd < 0) return -1;
	char b[16];
	int l = snprintf(b, sizeof b, "%d\n", n);
	int r = write(fd, b, (size_t)l) == l ? 0 : -1;
	close(fd);
	return r;
}

static int knob_left(void)
{
	FILE *f = fopen(KNOB, "r");
	int v = -1;
	if (f) { if (fscanf(f, "%d", &v) != 1) v = -1; fclose(f); }
	return v;
}

static const char *dev(void) { return DEV; }

/* the disk under /mnt and its knob: /dev/sda1 -> /sys/block/sda */
static int find_disk(void)
{
	FILE *f = fopen("/proc/mounts", "r");
	char d[64], m[64];
	int ok = 0;
	while (f && fscanf(f, "%63s %63s %*[^\n]", d, m) == 2)
		if (!strcmp(m, "/mnt") && !strncmp(d, "/dev/", 5)) { snprintf(DEV, sizeof DEV, "%s", d); ok = 1; }
	if (f) fclose(f);
	if (!ok) return -1;
	char name[64];
	snprintf(name, sizeof name, "%s", DEV + 5);
	for (int l = (int)strlen(name); l > 0; l--) {   /* the disk of a partition */
		snprintf(KNOB, sizeof KNOB, "/sys/block/%.*s/io-timeout-fail", l, name);
		if (access(KNOB, F_OK) == 0) return 0;
	}
	return -1;
}

/* the cache dropped: the next read goes to the disk */
static int remount(void)
{
	sync();
	if (umount("/mnt")) { printf("  umount: %s\n", strerror(errno)); return -1; }
	if (mount(dev(), "/mnt", "ext4", 0, 0)) { printf("  mount: %s\n", strerror(errno)); return -1; }
	return 0;
}

static void fill(unsigned char *b, int blk) { for (int i = 0; i < BS; i++) b[i] = (unsigned char)(blk * 7 + i); }

/* f: 8 blocks in one extent; g: 12 blocks two apart, so its extents do not
 * fit in the inode and an index block holds them */
static int make_files(void)
{
	unsigned char b[BS];
	int fd = open("/mnt/f", O_CREAT | O_TRUNC | O_WRONLY, 0644);
	int gd = open("/mnt/g", O_CREAT | O_TRUNC | O_WRONLY, 0644);
	if (fd < 0 || gd < 0) return -1;
	for (int i = 0; i < 8; i++) { fill(b, i); if (write(fd, b, BS) != BS) return -1; }
	for (int i = 0; i < 12; i++) { fill(b, i); if (pwrite(gd, b, BS, (off_t)i * 2 * BS) != BS) return -1; }
	fsync(fd); fsync(gd);
	close(fd); close(gd);
	return 0;
}

static int read_blk(const char *p, off_t off, unsigned char *b)
{
	int fd = open(p, O_RDONLY);
	if (fd < 0) return -errno;
	ssize_t r = pread(fd, b, BS, off);
	int e = errno;
	close(fd);
	return r == BS ? 0 : r < 0 ? -e : -1000;
}

static sigjmp_buf jb;
static volatile int got_sig;
static void on_sig(int s) { got_sig = s; siglongjmp(jb, 1); }

static void retried(void)
{
	unsigned char b[BS], want[BS];
	if (remount()) { check("remount", 0); return; }
	check("io-timeout-fail 2", knob(2) == 0);
	int r = read_blk("/mnt/f", 3 * BS, b);
	fill(want, 3);
	check("two timeouts: the read is retried and right", r == 0 && !memcmp(b, want, BS));
	check("both injected timeouts used", knob_left() == 0);
}

/* The disk dead from the start: nothing of f or g is in memory (a fresh
 * mount), so reads and a mapping must go to the disk. A filesystem whose
 * blocks are smaller than a page maps files by copying them in at mmap time
 * (mm/filecopy.c): there the mmap itself is the read and fails with EIO; with
 * a page cache the mmap succeeds and touching the page is SIGBUS (Linux).
 * Either way the bytes are never zeros. */
static void failed(void)
{
	unsigned char b[BS];
	if (remount()) { check("remount", 0); return; }
	int fd = open("/mnt/f", O_RDONLY), gd = open("/mnt/g", O_RDONLY);
	check("open", fd >= 0 && gd >= 0);
	knob(1000000);
	errno = 0;
	ssize_t r = pread(fd, b, BS, 5 * BS);
	check("read(2) of a dead disk is EIO", r < 0 && errno == EIO);
	r = pread(gd, b, BS, 22 * BS);
	int zeros = r == BS;
	for (int i = 0; zeros && i < BS; i++) if (b[i]) zeros = 0;
	if (r >= 0) printf("  extent index unreadable: read %zd bytes%s\n", r, zeros ? ", zeros" : "");
	check("unreadable extent index is EIO, not a hole", r < 0 && errno == EIO);
	errno = 0;
	unsigned char *m = mmap(NULL, 8 * BS, PROT_READ, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED) {
		if (errno != EIO) printf("  mmap of a dead disk: %s\n", strerror(errno));
		check("mmap of a dead disk fails with EIO or maps pages that fault", errno == EIO);
	} else {
		struct sigaction sa = { .sa_handler = on_sig };
		sigaction(SIGBUS, &sa, NULL);
		sigaction(SIGSEGV, &sa, NULL);
		got_sig = 0;
		volatile unsigned char v = 0;
		if (!sigsetjmp(jb, 1)) v = m[6 * BS + 1];
		(void)v;
		if (got_sig != SIGBUS) printf("  touching the page: signal %d, byte %d\n", got_sig, v);
		check("mapped page of a dead disk is SIGBUS", got_sig == SIGBUS);
		signal(SIGBUS, SIG_DFL); signal(SIGSEGV, SIG_DFL);
		munmap(m, 8 * BS);
	}
	knob(0);
	close(fd); close(gd);
}

static void recovered(void)
{
	unsigned char b[BS], want[BS];
	check("remount after the resets", remount() == 0);
	int ok = 1;
	for (int i = 0; i < 12 && ok; i++) {
		fill(want, i);
		ok = read_blk("/mnt/g", (off_t)i * 2 * BS, b) == 0 && !memcmp(b, want, BS);
	}
	check("the disk reads right after the resets", ok);
}

int main(void)
{
	setvbuf(stdout, 0, _IONBF, 0);
	if (find_disk()) { puts(DEV[0] ? "FAIL no io-timeout-fail for /mnt's disk" : "SKIP no disk at /mnt"); return DEV[0] ? 1 : 0; }
	if (make_files()) { puts("FAIL writing the files"); return 1; }
	retried();
	failed();
	recovered();
	unlink("/mnt/f"); unlink("/mnt/g");
	puts(fail ? "FAIL" : "OK");
	return fail;
}
