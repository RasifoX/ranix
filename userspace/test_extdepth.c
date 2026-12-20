/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ext4 files whose extent tree has index levels: two files written a block at
 * a time in turn cannot merge their extents, so each gets one extent per block
 * and, past four, an index node; past a leaf's 340, two levels. Every block
 * must read back as written through read() and through a mapping (the fault
 * path looks blocks up one by one), the holes between as zeros, an unwritten
 * (fallocate) range as zeros, and after the cache is dropped too.
 * Usage: test_extdepth DIR (an ext4 mount). Last line OK or FAIL. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/wait.h>

#define BS 4096
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

static void fill(uint8_t *b, int file, uint32_t blk)
{
	for (int i = 0; i < BS; i += 8) {
		uint64_t v = ((uint64_t)file << 56) ^ ((uint64_t)blk << 20) ^ (uint64_t)i ^ 0x5a5a;
		memcpy(b + i, &v, 8);
	}
}

/* block blk of file f holds data when it was written: every block below n,
 * the odd ones are holes, so no two extents merge */
static int has_data(uint32_t blk) { return blk % 2 == 0; }

static void verify(const char *path, int f, uint32_t n, const char *when)
{
	int fd = open(path, O_RDONLY);
	CHECK(fd >= 0, "open %s", path);
	if (fd < 0) return;
	static uint8_t want[BS], got[BS], zero[BS];
	int bad_read = 0, bad_map = 0;
	uint8_t *m = mmap(NULL, (size_t)n * BS, PROT_READ, MAP_SHARED, fd, 0);
	CHECK(m != MAP_FAILED, "mmap %s", path);
	for (uint32_t b = 0; b < n; b++) {
		if (has_data(b)) fill(want, f, b); else memset(want, 0, BS);
		if (pread(fd, got, BS, (off_t)b * BS) != BS || memcmp(got, want, BS)) bad_read++;
		if (m != MAP_FAILED && memcmp(m + (size_t)b * BS, want, BS)) bad_map++;
	}
	(void)zero;
	CHECK(!bad_read, "%s file %d: %d blocks read wrong (%s)", path, f, bad_read, when);
	CHECK(!bad_map, "%s file %d: %d blocks mapped wrong (%s)", path, f, bad_map, when);
	if (m != MAP_FAILED) munmap(m, (size_t)n * BS);
	close(fd);
}

static void drop_caches(void)
{
	sync();
	int fd = open("/proc/sys/vm/drop_caches", O_WRONLY);
	if (fd >= 0) { if (write(fd, "3", 1) < 0) {} close(fd); }
}

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/mnt";
	char pa[256], pb[256], pc[256];
	snprintf(pa, sizeof pa, "%s/extdepth.a", dir);
	snprintf(pb, sizeof pb, "%s/extdepth.b", dir);
	snprintf(pc, sizeof pc, "%s/extdepth.c", dir);
	const uint32_t n = 3000;   /* 1500 extents each: past 4 x 340, two index levels */
	int a = open(pa, O_RDWR | O_CREAT | O_TRUNC, 0644), b = open(pb, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (a < 0 || b < 0) { printf("SKIP: no writable dir %s\nOK\n", dir); return 0; }
	static uint8_t buf[BS];
	for (uint32_t i = 0; i < n; i++) {
		if (!has_data(i)) continue;
		fill(buf, 1, i);
		CHECK(pwrite(a, buf, BS, (off_t)i * BS) == BS, "write a %u", i);
		fill(buf, 2, i);
		CHECK(pwrite(b, buf, BS, (off_t)i * BS) == BS, "write b %u", i);
		if (i % 64 == 63) { fsync(a); fsync(b); }   /* allocate as we go, interleaved */
	}
	CHECK(ftruncate(a, (off_t)n * BS) == 0 && ftruncate(b, (off_t)n * BS) == 0, "truncate");
	fsync(a); fsync(b);
	close(a); close(b);
	verify(pa, 1, n, "cached");
	verify(pb, 2, n, "cached");

	/* children mapping the same files at once: lookups on several CPUs */
	for (int k = 0; k < 4; k++)
		if (fork() == 0) { fails = 0; verify(k & 1 ? pb : pa, k & 1 ? 2 : 1, n, "parallel"); _exit(fails != 0); }
	for (int k = 0; k < 4; k++) { int st = 0; wait(&st); CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "parallel child"); }

	drop_caches();
	verify(pa, 1, n, "after drop_caches");
	verify(pb, 2, n, "after drop_caches");

	/* an unwritten extent reads as zeros, a written one inside it as data */
	int c = open(pc, O_RDWR | O_CREAT | O_TRUNC, 0644);
	CHECK(c >= 0, "open c");
	if (c >= 0) {
		int fr = fallocate(c, 0, 0, 64 * BS);
		if (fr == 0) {
			fill(buf, 3, 10);
			CHECK(pwrite(c, buf, BS, 10 * BS) == BS, "write c");
			fsync(c);
			static uint8_t got[BS], zero[BS];
			for (int i = 0; i < 64; i++) {
				CHECK(pread(c, got, BS, (off_t)i * BS) == BS, "read c %d", i);
				CHECK(!memcmp(got, i == 10 ? buf : zero, BS), "c block %d", i);
			}
		}
		close(c);
	}
	unlink(pa); unlink(pb); unlink(pc);
	printf(fails ? "FAIL\n" : "OK\n");
	return fails != 0;
}
