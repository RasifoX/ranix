/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Mappings and I/O at the far end of the file offsets: off_t is signed, so a
 * range may not end past 2^63 - 1. mmap(2): EOVERFLOW; pread(2), lseek(2):
 * EINVAL. What lies past a file's end but in range is refused or a SIGBUS, and
 * the program's other memory keeps its bytes. Arguments: directories, /tmp if
 * none. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sendfile.h>
#include <unistd.h>

static int bad;
static sigjmp_buf out;
static void bus(int s) { (void)s; siglongjmp(out, 1); }

static void map(int fd, const char *dir, uint64_t off, int pages, int flags, int prot, int want)
{
	char *p = mmap(NULL, pages * 4096ul, prot, flags, fd, (off_t)off);
	int e = p == MAP_FAILED ? errno : 0;
	if (want >= 0 ? e != want : e != 0 && e != EOVERFLOW) {
		printf("FAIL: %s: mmap of %d pages at %llx, flags %x: %s, expected %s\n", dir, pages, (unsigned long long)off, flags,
		       e ? strerror(e) : "ok", want > 0 ? strerror(want) : "ok");
		bad = 1;
	}
	if (e) return;
	if (sigsetjmp(out, 1) == 0) {
		volatile char c = p[pages * 4096ul - 1];
		if (c) { printf("FAIL: %s: a byte past the end is %d\n", dir, c); bad = 1; }
	}
	munmap(p, pages * 4096ul);
}

int main(int argc, char **argv)
{
	struct sigaction sa = { .sa_handler = bus };
	sigaction(SIGBUS, &sa, NULL);
	for (int i = 1; i < argc || i == 1; i++) {
		const char *dir = i < argc ? argv[i] : "/tmp";
		char name[300], buf[5000], got[9000];
		snprintf(name, sizeof name, "%s/farmap.%d", dir, getpid());
		int fd = open(name, O_CREAT | O_RDWR | O_EXCL, 0600);
		memset(buf, 'a', sizeof buf);
		if (fd < 0 || write(fd, buf, sizeof buf) != sizeof buf) { printf("FAIL: %s: %s\n", name, strerror(errno)); return 1; }
		static const int fl[] = { MAP_SHARED, MAP_PRIVATE };
		static const int pr[] = { PROT_READ, PROT_READ | PROT_WRITE };
		for (int k = 0; k < 4; k++) {
			int f = fl[k & 1], p = pr[k >> 1];
			map(fd, dir, 0x7ffffffffffff000ull, 1, f, p, EOVERFLOW);
			map(fd, dir, 0x7ffffffffffff000ull, 4, f, p, EOVERFLOW);
			map(fd, dir, 0x7fffffffffffd000ull, 4, f, p, EOVERFLOW);
			map(fd, dir, 0x7fffffffffffe000ull, 1, f, p, -1);
			map(fd, dir, 0x8000000000000000ull, 1, f, p, EOVERFLOW);
			map(fd, dir, 0xffffffffffffe000ull, 1, f, p, EOVERFLOW);
			map(fd, dir, 0xfffffffffffff000ull, 4, f, p, EOVERFLOW);
			map(fd, dir, 0, 2, f, p, 0);
			map(fd, dir, 4096, 4, f, p, 0);
		}
		memset(got, 'b', sizeof got);
		static const off_t neg[] = { -1, -4096, -8192, INT64_MIN };
		for (int k = 0; k < 4; k++) {
			if (pread(fd, got, 4096, neg[k]) != -1 || errno != EINVAL) { printf("FAIL: %s: pread at %lld\n", dir, (long long)neg[k]); bad = 1; }
			if (lseek(fd, neg[k], SEEK_SET) != -1 || errno != EINVAL) { printf("FAIL: %s: lseek to %lld\n", dir, (long long)neg[k]); bad = 1; }
		}
		for (int k = 0; k < (int)sizeof got; k++) if (got[k] != 'b') { printf("FAIL: %s: byte %d changed\n", dir, k); bad = 1; break; }
		if (pread(fd, got, sizeof got, 0x7ffffffffffff000ll) > 0) { printf("FAIL: %s: bytes at the far end\n", dir); bad = 1; }
		/* grown past the far end: refused, or a SIGBUS where there is no file */
		for (int k = 0; k < 2; k++) {
			char *m = mmap(NULL, 4096, PROT_READ, fl[k], fd, 0x7fffffffffffe000ll);
			if (m == MAP_FAILED) continue;
			char *n = mremap(m, 4096, 4 * 4096, MREMAP_MAYMOVE);
			if (n == MAP_FAILED) { munmap(m, 4096); continue; }
			for (int j = 0; j < 4; j++)
				if (sigsetjmp(out, 1) == 0 && *(volatile char *)(n + j * 4096)) { printf("FAIL: %s: grown map, page %d has bytes\n", dir, j); bad = 1; }
			munmap(n, 4 * 4096);
		}
		int pi[2];
		if (pipe(pi) == 0) {
			for (int k = 0; k < 4; k++) {
				off_t o = neg[k];
				if (sendfile(pi[1], fd, &o, 4096) != -1 || errno != EINVAL) { printf("FAIL: %s: sendfile at %lld\n", dir, (long long)neg[k]); bad = 1; }
				o = neg[k];
				if (splice(fd, &o, pi[1], NULL, 4096, SPLICE_F_NONBLOCK) > 0) { printf("FAIL: %s: splice at %lld\n", dir, (long long)neg[k]); bad = 1; }
			}
			close(pi[0]); close(pi[1]);
		}
		close(fd);
		unlink(name);
	}
	puts(bad ? "FAIL" : "OK");
	return bad;
}
