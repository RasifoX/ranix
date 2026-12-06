// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* What is stored through a shared file mapping reaches the file: a whole
 * mapping written and unmapped, one unmapped from its middle first (the rest
 * split in two), one synced with msync and stored to again, each checked
 * byte for byte with read(). On a filesystem with no page cache this goes
 * through copies written back at msync/munmap; their write-back was skipped
 * when a buffer could not be had, and a linker's output kept zeroed pages.
 * Last, a child stores and exits without unmapping while /proc readers hold
 * its address space: the file must be written when the parent's wait returns
 * (the write-back ran at the last reference, a reader's, after the wait).
 * argv[1]: a directory on the filesystem to test. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)
#define PAGES 64

static unsigned char pat(long i, int round) { return (unsigned char)(i * 7 + i / 4096 + round * 31 + 1); }

/* first byte of path from 0 for len that is not the pattern of round, or -1 */
static long bad_byte(const char *p, long len, int round, long skip_lo, long skip_hi)
{
	static unsigned char b[PAGES * 4096];
	int fd = open(p, O_RDONLY);
	long n = fd >= 0 ? pread(fd, b, len, 0) : -1;
	if (fd >= 0) close(fd);
	if (n != len) return 0;
	for (long i = 0; i < len; i++)
		if ((i < skip_lo || i >= skip_hi) && b[i] != pat(i, round)) return i;
	return -1;
}

int main(int argc, char **argv)
{
	long pg = sysconf(_SC_PAGESIZE), len = PAGES * pg;
	char p[256];
	snprintf(p, sizeof p, "%s/fcwb.%d", argc > 1 ? argv[1] : "/tmp", getpid());

	for (int round = 0; round < 3; round++) {
		int fd = open(p, O_CREAT | O_TRUNC | O_RDWR, 0644);
		if (fd < 0 || ftruncate(fd, len)) { puts("FAIL setup"); return 1; }
		unsigned char *m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		if (m == MAP_FAILED) { puts("FAIL mmap"); return 1; }
		for (long i = 0; i < len; i++) m[i] = pat(i, round);
		long lo = 0, hi = 0;
		if (round == 1) {   /* the middle goes first: the entry splits */
			lo = 20 * pg; hi = 30 * pg;
			munmap(m + lo, hi - lo);
			munmap(m, lo);
			munmap(m + hi, len - hi);
		} else if (round == 2) {   /* msync, then more stores, then unmap */
			msync(m, len, MS_SYNC);
			long at = bad_byte(p, len, round, 0, 0);
			CHECK(at == -1, "round %d: after msync byte %ld is not what was stored", round, at);
			for (long i = 0; i < len; i += pg) m[i] = pat(i, round);   /* the same bytes again */
			m[5 * pg + 9] ^= 0xff;
			munmap(m, len);
			int f2 = open(p, O_RDWR);
			unsigned char c = pat(5 * pg + 9, round);
			pwrite(f2, &c, 1, 5 * pg + 9);   /* put it back for the check */
			close(f2);
		} else {
			munmap(m, len);
		}
		close(fd);
		long at = bad_byte(p, len, round, lo, hi);
		CHECK(at == -1, "round %d: byte %ld of the file is not what the mapping stored", round, at);
	}

	for (int round = 3; round < 13; round++) {
		int fd = open(p, O_CREAT | O_TRUNC | O_RDWR, 0644);
		if (fd < 0 || ftruncate(fd, len)) { puts("FAIL setup"); return 1; }
		int go[2];
		if (pipe(go)) return 1;
		pid_t c = fork();
		if (c == 0) {
			unsigned char *m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
			char x;
			if (read(go[0], &x, 1) != 1 || m == MAP_FAILED) _exit(2);
			for (long i = 0; i < len; i++) m[i] = pat(i, round);
			_exit(0);   /* no munmap, no msync: exit tears the mapping down */
		}
		pid_t rd = fork();
		if (rd == 0) {   /* a /proc reader, holding the child's address space now and then */
			char mp[64], b[4096];
			snprintf(mp, sizeof mp, "/proc/%d/maps", (int)c);
			for (;;) { int f = open(mp, O_RDONLY); if (f < 0) _exit(0); while (read(f, b, sizeof b) > 0) {} close(f); }
		}
		write(go[1], "g", 1);
		int ws;
		waitpid(c, &ws, 0);
		long at = bad_byte(p, len, round, 0, 0);
		kill(rd, SIGKILL);
		waitpid(rd, &ws, 0);
		close(go[0]); close(go[1]); close(fd);
		CHECK(at == -1, "round %d: when the wait returned, byte %ld was not yet what the child stored", round, at);
		if (at != -1) break;
	}
	unlink(p);
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
