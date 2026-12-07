// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* fallocate(PUNCH_HOLE | KEEP_SIZE) on hugetlbfs gives the huge pages wholly
 * inside the range back to the pool (start rounded up, end down) and keeps the
 * size; the hole reads zeros, a write or a mapping touch there takes a page
 * again, and a plain fallocate over it refills it. As Linux's
 * hugetlbfs_punch_hole (LTP hugefallocate01/02); Ranix said EOPNOTSUPP.
 * Runs on Ranix as root only (it grows the pool and mounts). OK. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

#define HP (2UL << 20)
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static long free_pages(void)
{
	FILE *f = fopen("/proc/meminfo", "r");
	char l[128];
	long v = -1;
	while (f && fgets(l, sizeof l, f))
		if (sscanf(l, "HugePages_Free: %ld", &v) == 1) break;
	if (f) fclose(f);
	return v;
}

static void pool(long n)
{
	FILE *w = fopen("/proc/sys/vm/nr_hugepages", "w");
	if (w) { fprintf(w, "%ld\n", n); fclose(w); }
}

static int run(int fd, long f0)
{
	if (fallocate(fd, 0, 0, 3 * HP)) FAIL("fallocate 3 pages");
	if (f0 - free_pages() != 3) FAIL("3 pages: used %ld", f0 - free_pages());
	if (pwrite(fd, "abc", 3, HP + 5) != 3) FAIL("pwrite");
	if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 1, HP))
		FAIL("punch inside one page");
	if (f0 - free_pages() != 3) FAIL("a partial range freed a page");
	if (fallocate(fd, FALLOC_FL_PUNCH_HOLE, 0, HP) == 0) FAIL("punch without KEEP_SIZE");
	if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, HP - 1, HP + 2))
		FAIL("punch page 1");
	if (f0 - free_pages() != 2) FAIL("page 1 not freed: used %ld", f0 - free_pages());
	struct stat st;
	if (fstat(fd, &st) || st.st_size != (off_t)(3 * HP)) FAIL("size changed");
	char b[4] = "xxx";
	if (pread(fd, b, 3, HP + 5) != 3 || memcmp(b, "\0\0\0", 3)) FAIL("hole does not read zeros");
	if (f0 - free_pages() != 2) FAIL("a read filled the hole");
	char *m = mmap(NULL, 3 * HP, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED) FAIL("mmap");
	m[HP + 7] = 'q';   /* a touch in the hole takes a page back */
	if (f0 - free_pages() != 3) FAIL("touch did not refill: used %ld", f0 - free_pages());
	if (pread(fd, b, 1, HP + 7) != 1 || b[0] != 'q') FAIL("store through the mapping lost");
	munmap(m, 3 * HP);
	if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, 3 * HP)) FAIL("punch all");
	if (free_pages() != f0) FAIL("punch all: free %ld want %ld", free_pages(), f0);
	if (pwrite(fd, "z", 1, 2 * HP) != 1 || f0 - free_pages() != 1) FAIL("write into hole");
	if (fallocate(fd, 0, 0, 3 * HP) || f0 - free_pages() != 3) FAIL("refill by fallocate");
	return 0;
}

int main(void)
{
	struct utsname u;
	if (geteuid() != 0 || uname(&u) != 0 || !strstr(u.release, "ranix")) { puts("OK"); return 0; }
	long f0 = free_pages();
	FILE *r = fopen("/proc/sys/vm/nr_hugepages", "r");
	long n0 = 0;
	if (!r || fscanf(r, "%ld", &n0) != 1) FAIL("nr_hugepages");
	fclose(r);
	pool(n0 + 4);
	f0 = free_pages();
	if (f0 < 4) FAIL("pool did not grow");
	mkdir("/tmp/hpunch", 0755);
	if (mount("none", "/tmp/hpunch", "hugetlbfs", 0, NULL)) FAIL("mount");
	int fd = open("/tmp/hpunch/f", O_RDWR | O_CREAT, 0600);
	int rc = fd < 0 ? (puts("FAIL open"), 1) : run(fd, f0);
	if (fd >= 0) close(fd);
	unlink("/tmp/hpunch/f");
	umount("/tmp/hpunch");
	rmdir("/tmp/hpunch");
	pool(n0);
	if (!rc) puts("OK");
	return rc;
}
