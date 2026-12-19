/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A shared writable mapping is written back when it changed, not for as long as
 * it exists: test_sharedwb DIR, on a filesystem with a disk under it. An fsync
 * with nothing new writes next to nothing, also that of another file; one byte
 * costs a page; and nothing stored is lost, also with stores landing all the
 * while, read back from the disk after the mapping and the cache are gone. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define PAGES 256
#define PG    4096
static int bad;
static char statf[128];
static uint64_t *map;
static volatile int stop;

static long written_kb(void)   /* by the disk the file is on, so far */
{
	unsigned long long v[7] = { 0 };
	FILE *f = fopen(statf, "r");
	if (!f || fscanf(f, "%llu %llu %llu %llu %llu %llu %llu", v, v + 1, v + 2, v + 3, v + 4, v + 5, v + 6) != 7) { perror(statf); exit(2); }
	fclose(f);
	return (long)(v[6] / 2);
}
static long sync_kb(int fd)
{
	long k = written_kb();
	if (fsync(fd)) { perror("fsync"); bad = 1; }
	return written_kb() - k;
}
static void *storer(void *a)
{
	(void)a;
	for (uint64_t n = 1; !stop; n++) for (int i = 0; i < PAGES; i += 7) map[(uint64_t)i * PG / 8 + n % 512] += n;
	return NULL;
}
static void drop(void) { int d = open("/proc/sys/vm/drop_caches", O_WRONLY); if (d >= 0) { if (write(d, "3", 1) != 1) perror("drop_caches"); close(d); } }

int main(int c, char **v)
{
	char p[256], q[256];
	const char *dir = c > 1 ? v[1] : ".";
	snprintf(p, sizeof p, "%s/sharedwb", dir);
	snprintf(q, sizeof q, "%s/sharedwb.other", dir);
	int fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0644), other = open(q, O_RDWR | O_CREAT | O_TRUNC, 0644);
	struct stat st;
	if (fd < 0 || other < 0 || ftruncate(fd, PAGES * PG) || fstat(fd, &st)) { perror(p); return 2; }
	snprintf(statf, sizeof statf, "/sys/dev/block/%u:%u/stat", major(st.st_dev), minor(st.st_dev));
	map = mmap(NULL, PAGES * PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (map == MAP_FAILED) { perror("mmap"); return 2; }
	for (int i = 0; i < PAGES; i++) map[i * PG / 8] = (uint64_t)i * 0x10001 + 1;

	long first = sync_kb(fd), idle = sync_kb(fd);
	if (write(other, "x", 1) != 1) perror("write");
	long oth = sync_kb(other);
	map[77 * PG / 8 + 3] = 42;
	long one = sync_kb(fd);
	printf("KB written by fsync: all new %ld, unchanged %ld, another file %ld, one page %ld\n", first, idle, oth, one);
	if (first < PAGES * 4) { puts("FAIL the first fsync did not write the file"); bad = 1; }
	if (idle > 128 || oth > 128 || one > 128) { puts("FAIL unchanged pages are written again"); bad = 1; }
	if (one < 4) { puts("FAIL the changed page was not written"); bad = 1; }

	pthread_t t;
	pthread_create(&t, NULL, storer, NULL);
	for (int i = 0; i < 30; i++) { if (fsync(fd)) perror("fsync"); usleep(2000); }
	stop = 1;
	pthread_join(t, NULL);
	uint64_t *want = malloc(PAGES * PG), *got = malloc(PAGES * PG);
	memcpy(want, map, PAGES * PG);
	munmap(map, PAGES * PG);
	if (fsync(fd)) perror("fsync");
	close(fd);
	drop();
	fd = open(p, O_RDONLY);
	for (long o = 0, n; o < PAGES * PG; o += n) if ((n = pread(fd, (char *)got + o, PAGES * PG - o, o)) <= 0) { perror("pread"); return 2; }
	for (int i = 0; i < PAGES * PG / 8; i++)
		if (got[i] != want[i]) { printf("FAIL page %d word %d: %llx on disk, %llx stored\n", i / 512, i % 512, (unsigned long long)got[i], (unsigned long long)want[i]); bad = 1; break; }
	unlink(p); unlink(q);
	puts(bad ? "FAILED" : "OK");
	return bad;
}
