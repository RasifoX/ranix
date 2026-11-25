/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A file mapped at a nonzero offset shows the bytes at that offset. On a 32-bit
 * arch libc maps through mmap2, whose offset counts 4096-byte units; taken as
 * bytes, page 2 of a file came back as page 0 (mips32: /dev/mem at 0x10000000
 * reached RAM). Checks offsets of 1, 2 and 7 units, private and shared, and a
 * read back through the file after a shared store. Prints FAIL lines, then OK
 * or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

int main(void)
{
	char path[] = "/tmp/mmapoffXXXXXX";
	int fd = mkstemp(path);
	if (fd < 0) { printf("FAIL mkstemp: %s\nFAIL\n", strerror(errno)); return 1; }
	unlink(path);
	enum { UNITS = 8, U = 4096 };
	static unsigned char buf[UNITS * U];
	for (int i = 0; i < UNITS * U; i++) buf[i] = (unsigned char)(i / U * 16 + 1);
	if (write(fd, buf, sizeof buf) != (ssize_t)sizeof buf) { printf("FAIL write\nFAIL\n"); return 1; }
	long pg = sysconf(_SC_PAGESIZE);
	static const int at[] = { 1, 2, 7 };
	for (unsigned i = 0; i < sizeof at / sizeof at[0]; i++) {
		off_t off = (off_t)at[i] * U;
		if (off % pg) continue;   /* a page larger than 4096 cannot start there */
		for (int shared = 0; shared < 2; shared++) {
			unsigned char *m = mmap(NULL, U, PROT_READ | PROT_WRITE, shared ? MAP_SHARED : MAP_PRIVATE, fd, off);
			CHECK(m != MAP_FAILED, "mmap at %d units: %s", at[i], strerror(errno));
			if (m == MAP_FAILED) continue;
			CHECK(m[0] == (unsigned char)(at[i] * 16 + 1) && m[U - 1] == m[0],
			      "%s map at %d units reads %02x, want %02x", shared ? "shared" : "private",
			      at[i], m[0], at[i] * 16 + 1);
			if (shared) {
				m[5] = 0xee;
				msync(m, U, MS_SYNC);
				unsigned char b = 0;
				if (pread(fd, &b, 1, off + 5) != 1) b = 0;
				CHECK(b == 0xee, "store through the shared map at %d units reached byte %02x", at[i], b);
			}
			munmap(m, U);
		}
	}
	close(fd);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
