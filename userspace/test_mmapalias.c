/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Every view of a page sees every store. On a CPU whose data cache is indexed
 * by virtual address and whose way is larger than a page (the BMIPS4350's 16 KB
 * way over 4 KB pages), a page mapped at two addresses of different "colour",
 * or seen by the kernel at one colour and by a task at another, sits in the
 * cache twice: a store through one view is not seen through the other.
 *
 * For each directory given (default /tmp and /dev/shm), a file of several
 * pages is mapped shared, page by page, at each of four colours (MAP_FIXED
 * inside a reserved range; EINVAL is an accepted answer, as Linux gives on such
 * CPUs for a misaligned shared map, but then an unfixed map must work). Checks:
 * the map shows what write() put there, read() shows a store through the map
 * (with and without msync), the map shows a later pwrite(), and two maps of one
 * page see each other's stores. Then /proc/self/mem: a store through it is seen
 * by a plain load, and a plain store is seen by a read of it. Where the kernel
 * counts mappings made at a colour other than their page's (Ranix /proc/vmstat
 * colour_map_miss), none of these may add to it.
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { if (fails < 40) { printf("FAIL " __VA_ARGS__); printf("\n"); } fails++; } } while (0)

enum { PAGES = 4, COLOURS = 4 };
static long pg;

/* a shared map of file page fpage at colour col (page index inside a reserved,
 * 64 KB-aligned range); NULL if refused with EINVAL and no unfixed map works */
static volatile unsigned char *map_at(int fd, int fpage, int col, unsigned char **resv, int *fixed)
{
	size_t span = 32 * (size_t)pg;
	unsigned char *r = mmap(NULL, span, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (r == MAP_FAILED) return NULL;
	uintptr_t base = ((uintptr_t)r + 16 * (size_t)pg - 1) & ~(uintptr_t)(16 * (size_t)pg - 1);
	*resv = r;
	void *m = mmap((void *)(base + (size_t)col * pg), pg, PROT_READ | PROT_WRITE,
	               MAP_SHARED | MAP_FIXED, fd, (off_t)fpage * pg);
	*fixed = 1;
	if (m == MAP_FAILED) {
		CHECK(errno == EINVAL, "fixed shared map, file page %d colour %d: %s", fpage, col, strerror(errno));
		m = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)fpage * pg);
		*fixed = 0;
		if (m == MAP_FAILED) { CHECK(0, "unfixed shared map, file page %d: %s", fpage, strerror(errno)); return NULL; }
	}
	return m;
}

static void unmap_at(volatile unsigned char *m, unsigned char *resv, int fixed)
{
	if (!fixed) munmap((void *)m, pg);
	munmap(resv, 32 * (size_t)pg);
}

static unsigned char fget(int fd, off_t at)
{
	unsigned char b = 0;
	if (pread(fd, &b, 1, at) != 1) return 0;
	return b;
}

static void one(const char *dir, int fd, int fpage, int col)
{
	unsigned char *ra, *rb; int fa, fb;
	volatile unsigned char *a = map_at(fd, fpage, col, &ra, &fa);
	if (!a) return;
	off_t at = (off_t)fpage * pg;
	unsigned char want = (unsigned char)(fpage * 16 + 1);
	CHECK(a[0] == want && a[pg - 1] == want, "%s page %d colour %d: map reads %02x, file has %02x",
	      dir, fpage, col, a[0], want);
	unsigned char v = (unsigned char)(0x80 + fpage * COLOURS + col);
	a[8] = v;
	CHECK(fget(fd, at + 8) == v, "%s page %d colour %d: read() missed a store through the map (%02x, want %02x)",
	      dir, fpage, col, fget(fd, at + 8), v);
	a[9] = v;
	msync((void *)a, pg, MS_SYNC);
	CHECK(fget(fd, at + 9) == v, "%s page %d colour %d: after msync read() has %02x, want %02x",
	      dir, fpage, col, fget(fd, at + 9), v);
	(void)a[16];   /* the line is in the cache through the map */
	unsigned char w = (unsigned char)~v;
	if (pwrite(fd, &w, 1, at + 16) != 1) CHECK(0, "pwrite: %s", strerror(errno));
	CHECK(a[16] == w, "%s page %d colour %d: map missed a pwrite (%02x, want %02x)", dir, fpage, col, a[16], w);
	for (int c2 = 0; c2 < COLOURS; c2++) {
		if (c2 == col) continue;
		volatile unsigned char *b = map_at(fd, fpage, c2, &rb, &fb);
		if (!b) continue;
		(void)b[24]; (void)a[24];   /* both views cached */
		a[24] = (unsigned char)(v + c2);
		CHECK(b[24] == (unsigned char)(v + c2), "%s page %d: colour %d missed a store through colour %d (%02x, want %02x)",
		      dir, fpage, c2, col, b[24], (unsigned char)(v + c2));
		b[25] = (unsigned char)(w + c2);
		CHECK(a[25] == (unsigned char)(w + c2), "%s page %d: colour %d missed a store through colour %d (%02x, want %02x)",
		      dir, fpage, col, c2, a[25], (unsigned char)(w + c2));
		unmap_at(b, rb, fb);
	}
	unmap_at(a, ra, fa);
	unsigned char restore[32];
	memset(restore, want, sizeof restore);
	if (pwrite(fd, restore, sizeof restore, at) != (ssize_t)sizeof restore) CHECK(0, "restore: %s", strerror(errno));
}

static void file_case(const char *dir)
{
	struct stat st;
	if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) { printf("skip %s: no such directory\n", dir); return; }
	char path[256];
	snprintf(path, sizeof path, "%s/mmapaliasXXXXXX", dir);
	int fd = mkstemp(path);
	if (fd < 0) { CHECK(0, "mkstemp in %s: %s", dir, strerror(errno)); return; }
	unlink(path);
	unsigned char *buf = malloc((size_t)PAGES * pg);
	for (long i = 0; i < PAGES * pg; i++) buf[i] = (unsigned char)(i / pg * 16 + 1);
	if (write(fd, buf, (size_t)PAGES * pg) != (ssize_t)(PAGES * pg)) CHECK(0, "write %s: %s", dir, strerror(errno));
	free(buf);
	for (int p = 0; p < PAGES; p++)
		for (int c = 0; c < COLOURS; c++) one(dir, fd, p, c);
	close(fd);
}

/* /proc/self/mem reaches the page through the kernel's own view */
static void procmem_case(void)
{
	int fd = open("/proc/self/mem", O_RDWR);
	if (fd < 0) { printf("skip /proc/self/mem: %s\n", strerror(errno)); return; }
	volatile unsigned char *m = mmap(NULL, COLOURS * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (m == MAP_FAILED) { CHECK(0, "anon map: %s", strerror(errno)); close(fd); return; }
	for (int c = 0; c < COLOURS; c++) {
		volatile unsigned char *p = m + (size_t)c * pg;
		p[0] = 0x11; (void)p[0];
		unsigned char v = (unsigned char)(0x40 + c);
		if (pwrite(fd, &v, 1, (off_t)(uintptr_t)p) != 1) { CHECK(0, "pwrite /proc/self/mem: %s", strerror(errno)); continue; }
		CHECK(p[0] == v, "/proc/self/mem page %d: a load missed its store (%02x, want %02x)", c, p[0], v);
		p[1] = (unsigned char)(v + 1);
		unsigned char b = 0;
		if (pread(fd, &b, 1, (off_t)(uintptr_t)(p + 1)) != 1) b = 0;
		CHECK(b == (unsigned char)(v + 1), "/proc/self/mem page %d: missed a plain store (%02x, want %02x)", c, b, v + 1);
	}
	munmap((void *)m, COLOURS * pg);
	close(fd);
}

/* a /proc/vmstat field, -1 when there is none */
static long long vmstat(const char *name)
{
	FILE *f = fopen("/proc/vmstat", "r");
	if (!f) return -1;
	char k[64]; long long v, r = -1;
	while (fscanf(f, "%63s %lld", k, &v) == 2)
		if (!strcmp(k, name)) { r = v; break; }
	fclose(f);
	return r;
}

int main(int argc, char **argv)
{
	pg = sysconf(_SC_PAGESIZE);
	long long miss0 = vmstat("colour_map_miss");
	if (argc > 1) for (int i = 1; i < argc; i++) file_case(argv[i]);
	else { file_case("/tmp"); file_case("/dev/shm"); }
	procmem_case();
	long long miss1 = vmstat("colour_map_miss");
	if (miss0 >= 0) CHECK(miss1 == miss0, "%lld mappings at another colour than their page's", miss1 - miss0);
	printf("%d checks, %d failed\n", checks, fails);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
