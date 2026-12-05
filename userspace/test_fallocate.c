/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* fallocate must reserve real space or fail: on a tmpfs with a size= limit a
 * loop of fallocate calls has to end in ENOSPC (it used to return 0 forever, and
 * LTP fallocate05 made a 22 TB sparse file), the space has to show in statfs and
 * st_blocks, KEEP_SIZE keeps st_size, punching a hole gives the space back, and a
 * call that cannot be satisfied leaves nothing allocated.
 *
 * test_fallocate [DIR]: DIR is a directory on a tmpfs mounted with size=. Without
 * it the test mounts its own 8 MB tmpfs (root, or an unshared user namespace on a
 * Linux that allows it); when that is impossible it works in /dev/shm and skips
 * the parts that need a small filesystem. Prints OK last.
 *
 * It keeps the older cases of this file too: fallocate grows and zero-fills, a
 * read-only fd is EBADF, and copy_file_range honours explicit offsets. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef FALLOC_FL_KEEP_SIZE
#define FALLOC_FL_KEEP_SIZE  1
#define FALLOC_FL_PUNCH_HOLE 2
#endif

static int fails;

#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static char dir[600];

static int make(const char *name)
{
	char p[600];
	snprintf(p, sizeof p, "%s/%s", dir, name);
	int fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) printf("FAIL: create %s: %s\n", p, strerror(errno)), fails++;
	return fd;
}

static void drop(const char *name)
{
	char p[600];
	snprintf(p, sizeof p, "%s/%s", dir, name);
	unlink(p);
}

/* blocks of 512 bytes the file holds; free bytes on the filesystem */
static long long blocks(int fd)
{
	struct stat st;
	return fstat(fd, &st) ? -1 : (long long)st.st_blocks;
}

static long long freebytes(void)
{
	struct statfs sf;
	return statfs(dir, &sf) ? -1 : (long long)sf.f_bfree * (long long)sf.f_bsize;
}

static long long fsize(int fd)
{
	struct stat st;
	return fstat(fd, &st) ? -1 : (long long)st.st_size;
}

static void test_basic(void)
{
	int fd = make("basic");
	if (fd < 0) return;
	long long f0 = freebytes();
	CHECK(fallocate(fd, 0, 0, 1 << 20) == 0, "fallocate 1 MB: %s", strerror(errno));
	CHECK(fsize(fd) == 1 << 20, "size after fallocate is %lld", fsize(fd));
	CHECK(blocks(fd) >= (1 << 20) / 512, "st_blocks %lld after 1 MB fallocate", blocks(fd));
	CHECK(f0 - freebytes() >= 1 << 20, "statfs shows %lld bytes taken", f0 - freebytes());
	char b[4096];
	memset(b, 0xAA, sizeof b);
	CHECK(pread(fd, b, sizeof b, 500000) == (ssize_t)sizeof b, "read back");
	char z[4096];
	memset(z, 0, sizeof z);
	CHECK(!memcmp(b, z, sizeof b), "allocated bytes read as zeros");
	/* what is there stays: allocating over data changes neither it nor the size */
	memset(b, 0x5C, sizeof b);
	CHECK(pwrite(fd, b, sizeof b, 8192) == (ssize_t)sizeof b, "write");
	long long bl = blocks(fd);
	CHECK(fallocate(fd, 0, 0, 1 << 20) == 0, "fallocate over allocated space");
	char c[4096];
	CHECK(pread(fd, c, sizeof c, 8192) == (ssize_t)sizeof c && !memcmp(b, c, sizeof c), "data survives fallocate");
	CHECK(blocks(fd) == bl, "no new blocks for allocated range: %lld vs %lld", blocks(fd), bl);
	/* the tail of the last page past the old EOF is zeros */
	CHECK(ftruncate(fd, 100) == 0, "shrink");
	CHECK(fallocate(fd, 0, 0, 5000) == 0 && fsize(fd) == 5000, "grow within pages");
	CHECK(pread(fd, c, 1000, 100) == 1000 && !memcmp(c, z, 1000), "bytes between old and new EOF are zeros");
	close(fd);
	drop("basic");
}

static void test_keep_size(void)
{
	int fd = make("keep");
	if (fd < 0) return;
	long long f0 = freebytes();
	CHECK(fallocate(fd, FALLOC_FL_KEEP_SIZE, 0, 2 << 20) == 0, "KEEP_SIZE: %s", strerror(errno));
	CHECK(fsize(fd) == 0, "KEEP_SIZE kept st_size, now %lld", fsize(fd));
	CHECK(blocks(fd) >= (2 << 20) / 512, "KEEP_SIZE raised st_blocks to %lld", blocks(fd));
	CHECK(f0 - freebytes() >= 2 << 20, "KEEP_SIZE took %lld bytes in statfs", f0 - freebytes());
	char b[64];
	CHECK(read(fd, b, sizeof b) == 0, "nothing to read past the size");
	/* a write inside the reserved range grows the size and takes no new space */
	CHECK(pwrite(fd, "x", 1, 4096) == 1 && fsize(fd) == 4097, "write into the reserved range");
	CHECK(ftruncate(fd, 0) == 0 && blocks(fd) == 0, "truncate to 0 gives back what KEEP_SIZE took: %lld", blocks(fd));
	CHECK(freebytes() >= f0 - 4096, "free space is back");
	close(fd);
	drop("keep");
}

static void test_punch(void)
{
	int fd = make("punch");
	if (fd < 0) return;
	CHECK(fallocate(fd, 0, 0, 1 << 20) == 0, "fallocate");
	long long b0 = blocks(fd), f0 = freebytes();
	CHECK(fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 4096, 512 * 1024) == 0, "punch: %s", strerror(errno));
	CHECK(fsize(fd) == 1 << 20, "punch keeps the size, now %lld", fsize(fd));
	CHECK(b0 - blocks(fd) >= 512 * 1024 / 512, "punch lowered st_blocks by %lld", b0 - blocks(fd));
	CHECK(freebytes() - f0 >= 512 * 1024, "punch gave %lld bytes back", freebytes() - f0);
	CHECK(fallocate(fd, FALLOC_FL_PUNCH_HOLE, 0, 4096) < 0 && errno == EOPNOTSUPP, "PUNCH_HOLE without KEEP_SIZE is EOPNOTSUPP");
	CHECK(fallocate(fd, 0x80, 0, 4096) < 0 && errno == EOPNOTSUPP, "an unknown mode is EOPNOTSUPP");
	close(fd);
	drop("punch");
}

/* from the old version of this test: fallocate grows and zero-fills, a read-only
 * fd is EBADF; copy_file_range honours explicit offsets and advances them */
static void test_grow_cfr(void)
{
	int fd = make("grow");
	if (fd < 0) return;
	CHECK(write(fd, "hi", 2) == 2, "write");
	CHECK(fallocate(fd, 0, 0, 4096) == 0, "fallocate 4096: %s", strerror(errno));
	CHECK(fsize(fd) == 4096, "size after fallocate is %lld", fsize(fd));
	char buf[16];
	CHECK(pread(fd, buf, sizeof buf, 100) == (ssize_t)sizeof buf, "pread");
	for (unsigned i = 0; i < sizeof buf; i++) CHECK(buf[i] == 0, "nonzero byte at %u", i);
	char p[600];
	snprintf(p, sizeof p, "%s/grow", dir);
	int rfd = open(p, O_RDONLY);
	errno = 0;
	CHECK(fallocate(rfd, 0, 0, 8192) == -1 && errno == EBADF, "read-only fd: errno %d", errno);
	close(rfd);
	close(fd);
	drop("grow");

	int s = make("cfr_src"), d = make("cfr_dst");
	if (s < 0 || d < 0) return;
	CHECK(write(s, "0123456789", 10) == 10 && write(d, "..........", 10) == 10, "write sources");
	off_t in_off = 4, out_off = 2;
	ssize_t n = syscall(SYS_copy_file_range, s, &in_off, d, &out_off, (size_t)3, 0u);
	CHECK(n == 3, "copy_file_range gave %zd", n);
	CHECK(in_off == 7 && out_off == 5, "offsets moved to %lld %lld", (long long)in_off, (long long)out_off);
	char db[16];
	CHECK(pread(d, db, 10, 0) == 10 && !memcmp(db, "..456.....", 10), "copied bytes");
	close(s);
	close(d);
	drop("cfr_src");
	drop("cfr_dst");
}

/* the loop that never ended: grow a file chunk by chunk until the tmpfs says no */
/* a one-page file: the page tree's root is that page, and every index past it
 * once read as present, so fallocate reserved nothing and SEEK_HOLE missed the hole */
static void test_one_page(void)
{
	int fd = make("onepage");
	if (fd < 0) return;
	CHECK(pwrite(fd, "x", 1, 0) == 1, "write the first byte");
	long long b0 = blocks(fd);
	CHECK(fallocate(fd, 0, 0, 1 << 20) == 0, "fallocate 1 MB: %s", strerror(errno));
	CHECK(blocks(fd) >= b0 + (1 << 20) / 512 - 8, "1 MB fallocated on a one-page file holds %lld blocks", blocks(fd));
	close(fd);
	drop("onepage");
	fd = make("onehole");
	if (fd < 0) return;
	CHECK(pwrite(fd, "x", 1, 0) == 1 && ftruncate(fd, 3 * 4096) == 0, "one page then a hole");
	off_t h = lseek(fd, 0, SEEK_HOLE);
	CHECK(h == 4096, "SEEK_HOLE after one page of data: %lld", (long long)h);
	close(fd);
	drop("onehole");
}

static void test_enospc(void)
{
	long long free0 = freebytes();
	int fd = make("fill");
	if (fd < 0) return;
	long long chunk = 1 << 20, limit = free0 / chunk + 8, n = 0, off = 0;
	int r = 0;
	while (n < limit && (r = fallocate(fd, 0, off, chunk)) == 0) { off += chunk; n++; }
	CHECK(n < limit, "fallocate went on succeeding after %lld MB on a %lld MB filesystem", n, free0 >> 20);
	CHECK(r < 0 && errno == ENOSPC, "the full tmpfs said %s, not ENOSPC", r ? strerror(errno) : "0");
	CHECK(fsize(fd) == off, "a failed fallocate left the size at %lld, not %lld", fsize(fd), off);
	CHECK(freebytes() < 2 * chunk, "the filesystem is full: %lld bytes free", freebytes());
	long long bl = blocks(fd), fb = freebytes();
	/* nothing is left allocated by calls that fail, with or without KEEP_SIZE */
	CHECK(fallocate(fd, 0, off, 1LL << 40) < 0 && errno == ENOSPC, "1 TB past the end: %s", strerror(errno));
	CHECK(fallocate(fd, FALLOC_FL_KEEP_SIZE, off, 1LL << 40) < 0 && errno == ENOSPC, "1 TB KEEP_SIZE: %s", strerror(errno));
	CHECK(fsize(fd) == off && blocks(fd) == bl && freebytes() == fb, "a failed fallocate changed size %lld blocks %lld free %lld",
	      fsize(fd), blocks(fd), freebytes());
	/* LTP fallocate05: 22 TB of range on a full filesystem is ENOSPC, not a sparse file */
	CHECK(fallocate(fd, 0, 0, 22LL << 40) == -1 && errno == ENOSPC, "22 TB: %s", strerror(errno));
	CHECK(fsize(fd) == off, "22 TB left the size alone");
	/* a second file with room for part of the request gets nothing of it */
	drop("fill");
	close(fd);
	fd = make("part");
	if (fd < 0) return;
	CHECK(pwrite(fd, "x", 1, 0) == 1, "write the first byte");
	long long free1 = freebytes(), bl1 = blocks(fd);
	CHECK(fallocate(fd, 0, 0, free1 + (4 << 20)) < 0 && errno == ENOSPC, "a request over the free space: %s", strerror(errno));
	CHECK(freebytes() == free1 && blocks(fd) == bl1 && fsize(fd) == 1, "partial work was not undone: free %lld vs %lld, blocks %lld vs %lld",
	      freebytes(), free1, blocks(fd), bl1);
	CHECK(fallocate(fd, 0, 0, free1 - (1 << 20)) == 0, "a request that fits still works: %s", strerror(errno));
	close(fd);
	drop("part");
	CHECK(freebytes() >= free0 - 4096, "everything is free again: %lld of %lld", freebytes(), free0);
}

/* a private small tmpfs: as root, or as root of a new user namespace */
static int mount_own(char *where)
{
	if (geteuid() != 0) {
		uid_t u = geteuid();
		gid_t g = getegid();
		char m[64];
		if (unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0) return -1;
		int f = open("/proc/self/setgroups", O_WRONLY);
		if (f >= 0) { if (write(f, "deny", 4) < 0) { } close(f); }
		snprintf(m, sizeof m, "0 %u 1", u);
		f = open("/proc/self/uid_map", O_WRONLY);
		if (f < 0 || write(f, m, strlen(m)) < 0) return -1;
		close(f);
		snprintf(m, sizeof m, "0 %u 1", g);
		f = open("/proc/self/gid_map", O_WRONLY);
		if (f < 0 || write(f, m, strlen(m)) < 0) return -1;
		close(f);
	}
	snprintf(where, 256, "/tmp/falloc.XXXXXX");
	if (!mkdtemp(where)) return -1;
	if (mount("falloc", where, "tmpfs", 0, "size=8M") != 0) { rmdir(where); return -1; }
	return 0;
}

int main(int argc, char **argv)
{
	int own = 0, small = 1;
	if (argc > 1) snprintf(dir, sizeof dir, "%s", argv[1]);
	else if (mount_own(dir) == 0) own = 1;
	else {
		snprintf(dir, sizeof dir, "/dev/shm");
		small = 0;
		printf("NOTE: no private tmpfs here, working in %s without the ENOSPC part\n", dir);
	}
	struct statfs sf;
	if (statfs(dir, &sf) != 0) { printf("FAIL: statfs %s\n", dir); return 1; }
	/* a limit of a few hundred MB at most is a filesystem the loop can fill */
	if (small && (long long)sf.f_blocks * (long long)sf.f_bsize > (1LL << 30)) {
		printf("NOTE: %s is too big to fill, skipping the ENOSPC part\n", dir);
		small = 0;
	}

	/* a name per run: /dev/shm is shared */
	char sub[600];
	snprintf(sub, sizeof sub, "%s/falloc.%d", dir, (int)getpid());
	if (mkdir(sub, 0700) != 0) { printf("FAIL: mkdir %s\n", sub); return 1; }
	snprintf(dir, sizeof dir, "%s", sub);

	test_grow_cfr();
	test_basic();
	test_keep_size();
	test_punch();
	test_one_page();
	if (small) test_enospc();

	rmdir(dir);
	if (own) {
		char top[512];
		snprintf(top, sizeof top, "%s", dir);
		*strrchr(top, '/') = 0;
		umount(top);
		rmdir(top);
	}
	if (fails) { printf("%d failed\n", fails); return 1; }
	puts("OK");
	return 0;
}
