/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /proc/meminfo as Linux's si_mem_available and meminfo_proc_show define it.
 *  - MemAvailable is free memory less the reserve (the high watermark, which
 *    Linux derives from vm.min_free_kbytes and 0.1% of RAM) plus the page cache
 *    and reclaimable slab, less their own share of the low watermark: never
 *    below MemFree less that reserve, nor above MemTotal.
 *  - Data put in a shmem file (tmpfs, memfd) shows in Cached and Shmem and
 *    leaves both when the file goes (nothing is left counted after it).
 *  - MemTotal is usable RAM: the System RAM of /proc/iomem less the kernel
 *    image, which Linux lists under it (Kernel code, data, bss).
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static int fails;
#define FAIL(...) do { printf("FAIL "); printf(__VA_ARGS__); printf("\n"); fails++; } while (0)

static long mi(const char *key)
{
	FILE *f = fopen("/proc/meminfo", "r");
	if (!f) return -1;
	char line[256];
	size_t kl = strlen(key);
	long v = -1;
	while (fgets(line, sizeof line, f))
		if (!strncmp(line, key, kl) && line[kl] == ':') { v = strtol(line + kl + 1, NULL, 10); break; }
	fclose(f);
	return v;
}

static long read_long(const char *path)
{
	FILE *f = fopen(path, "r");
	long v = -1;
	if (f) { if (fscanf(f, "%ld", &v) != 1) v = -1; fclose(f); }
	return v;
}

/* the reserve MemAvailable leaves aside on Linux at most: the high watermark,
 * and on a machine with zones their lowmem reserve (up to 1/32 of RAM) */
static long reserve_kb(long total)
{
	long min = read_long("/proc/sys/vm/min_free_kbytes");
	if (min < 0) return -1;
	long step = min / 4 > total / 1000 ? min / 4 : total / 1000;
	return min + 2 * step + total / 32;
}

static void check_bounds(void)
{
	long total = mi("MemTotal"), freek = mi("MemFree"), avail = mi("MemAvailable");
	long res = reserve_kb(total);
	if (total <= 0 || freek < 0 || avail < 0) { FAIL("meminfo unreadable"); return; }
	if (res < 0) { FAIL("no vm.min_free_kbytes"); return; }
	if (avail < freek - res)
		FAIL("MemAvailable %ld kB below MemFree %ld kB less the reserve %ld kB", avail, freek, res);
	if (avail > total) FAIL("MemAvailable %ld kB above MemTotal %ld kB", avail, total);
}

/* 32 MB in a shmem file (a tmpfs file, a memfd): Cached and Shmem rise by it
 * and fall back when it goes */
static void check_shmem_file(const char *what, int fd, const char *unlink_path)
{
	static char buf[1 << 20];
	memset(buf, 0x5a, sizeof buf);
	const long mb = 32;
	long c0 = mi("Cached"), s0 = mi("Shmem");
	for (long i = 0; i < mb; i++)
		if (write(fd, buf, sizeof buf) != (ssize_t)sizeof buf) { FAIL("write %s", what); break; }
	long c1 = mi("Cached"), s1 = mi("Shmem");
	close(fd);
	if (unlink_path) unlink(unlink_path);
	long c2 = mi("Cached"), s2 = mi("Shmem");
	long want = mb * 1024, slack = 4096;
	if (s1 - s0 < want - slack || s1 - s0 > want + slack) FAIL("Shmem grew %ld kB with a %ld kB %s", s1 - s0, want, what);
	if (c1 - c0 < want - slack) FAIL("Cached grew %ld kB with a %ld kB %s", c1 - c0, want, what);
	if (s2 > s0 + slack) FAIL("Shmem %ld kB after the %s went, %ld before", s2, what, s0);
	if (c1 - c2 < want - slack) FAIL("Cached fell %ld kB when the %ld kB %s went", c1 - c2, want, what);
	printf("%s %ld MB: Cached %ld -> %ld -> %ld, Shmem %ld -> %ld -> %ld kB\n", what, mb, c0, c1, c2, s0, s1, s2);
}

static void check_shmem(void)
{
	char path[64];
	snprintf(path, sizeof path, "/dev/shm/memavail.%d", (int)getpid());
	int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0600);
	if (fd >= 0) check_shmem_file("tmpfs file", fd, path);
	else printf("skip tmpfs: %s not writable\n", path);
	fd = memfd_create("memavail", 0);
	if (fd >= 0) check_shmem_file("memfd", fd, NULL);
	else FAIL("memfd_create");
}

/* System RAM in /proc/iomem, and the kernel image lines under it */
static void check_total(void)
{
	FILE *f = fopen("/proc/iomem", "r");
	if (!f) { printf("skip total: no /proc/iomem\n"); return; }
	char line[256];
	unsigned long long ram = 0, image = 0, s, e;
	int seen = 0;
	while (fgets(line, sizeof line, f)) {
		char *p = line;
		int nested = *p == ' ';
		while (*p == ' ') p++;
		if (sscanf(p, "%llx-%llx", &s, &e) != 2) continue;
		if (!s && !e) { fclose(f); printf("skip total: /proc/iomem without addresses (not root)\n"); return; }
		if (!nested && strstr(p, ": System RAM")) ram += e - s + 1;
		if (nested && (strstr(p, ": Kernel code") || strstr(p, ": Kernel data") ||
		               strstr(p, ": Kernel rodata") || strstr(p, ": Kernel bss"))) { image += e - s + 1; seen = 1; }
	}
	fclose(f);
	long total = mi("MemTotal");
	if (!seen) FAIL("no Kernel code/data/bss under System RAM in /proc/iomem");
	if ((unsigned long long)total * 1024 > ram - image)
		FAIL("MemTotal %ld kB above System RAM %llu kB less the kernel image %llu kB", total, ram >> 10, image >> 10);
	printf("System RAM %llu kB, kernel image %llu kB, MemTotal %ld kB\n", ram >> 10, image >> 10, total);
}

int main(void)
{
	check_bounds();
	check_shmem();
	check_bounds();
	check_total();
	puts(fails ? "FAIL" : "OK");
	return fails ? 1 : 0;
}
