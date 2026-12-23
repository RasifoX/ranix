/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A disk whose power goes, from the log ext4rw keeps with EXT4RW_LOG=FILE
 * (hostio.c): every write, flush and promise of a run in order.
 *   cutpower LOG                  how many writes and flushes it holds
 *   cutpower LOG IMAGE N SEED     IMAGE, a copy from before the run, becomes what
 *       may be on the disk when the power goes after N of them: all that was
 *       written before the last flush, and of the later writes each 4 KB piece or
 *       not, as a drive's cache leaves them (SEED 0: all of them). Prints the
 *       promises made by then (fsyncs that had returned), as arguments for
 *   cutpower check DIR WAL DB NEW WHOLE   the files of the stages in extents.c,
 *       copied out of the image into DIR, hold what those fsyncs promised, and
 *       nothing that was not written to them */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "promise.h"

static uint8_t *slurp(const char *path, size_t *n)
{
	struct stat st;
	int fd = open(path, O_RDONLY);
	if (fd < 0 || fstat(fd, &st)) { if (fd >= 0) close(fd); return NULL; }
	uint8_t *p = malloc((size_t)st.st_size + 1);
	if (!p || read(fd, p, (size_t)st.st_size) != (ssize_t)st.st_size) { fprintf(stderr, "cutpower: read %s\n", path); exit(2); }
	close(fd);
	*n = (size_t)st.st_size;
	return p;
}

/* q: the sector at byte `at` of a page of p_db; is it version v's? */
static int db_sector_is(const uint8_t *q, uint32_t v, uint32_t at)
{
	uint32_t k = at ? 0 : 4;
	if (!at && memcmp(q, &v, 4)) return 0;
	for (; k < 512; k++)
		if (q[k] != db_byte(v, at + k)) return 0;
	return 1;
}

/* A file that only grew: at least the promised bytes, and none that were not written. */
static int check_log(const char *dir, const char *name, uint32_t promised)
{
	char path[512];
	size_t n = 0;
	snprintf(path, sizeof path, "%s/%s", dir, name);
	uint8_t *p = slurp(path, &n);
	if (promised && (!p || n < promised)) { printf("%s: %zu bytes, fsync promised %u\n", name, n, promised); return 1; }
	for (uint32_t i = 0; p && i < n; i++)
		if (p[i] != wal_byte(i)) { printf("%s: byte %u of %zu (%u promised) is not what was written\n", name, i, n, promised); return 1; }
	free(p);
	return 0;
}

static int check(const char *dir, uint32_t wal, uint32_t db, uint32_t nw, uint32_t whole)
{
	char path[512];
	size_t n = 0;
	int bad = 0;
	uint8_t *p;
	if (check_log(dir, "p_wal", wal) || check_log(dir, "p_idle", 0)) return 1;
	snprintf(path, sizeof path, "%s/p_db", dir);
	p = slurp(path, &n);
	for (uint32_t pg = 0; db && pg < DB_PAGES; pg++) {   /* the newest promised version; of the page being written over, any part of the next */
		uint32_t want = 0, next = db_page(db + 1) == pg ? db + 1 : 0;
		for (uint32_t i = 1; i <= db; i++) if (db_page(i) == pg) want = i;
		if (!want) continue;
		if (!p || n < (size_t)(pg + 1) * DB_PSIZE) { printf("p_db: %zu bytes, page %u was fsynced\n", n, pg); return 1; }
		for (uint32_t at = 0; at < DB_PSIZE; at += 512) {
			const uint8_t *q = p + (size_t)pg * DB_PSIZE + at;
			if (db_sector_is(q, want, at) || (next && db_sector_is(q, next, at))) continue;
			printf("p_db: page %u is not version %u, which fsync promised, at byte %u\n", pg, want, at);
			bad++;
			break;
		}
	}
	free(p);
	for (uint32_t i = 1; i <= 99; i++) {   /* those not promised yet too: contents are on the disk before what points at them */
		snprintf(path, sizeof path, "%s/p%03u", dir, i);
		p = slurp(path, &n);
		if (i > nw && !p) continue;
		if (i <= nw && (!p || n != new_size(i))) { printf("p%03u: %s, fsync promised %u bytes\n", i, p ? "another size" : "not there", new_size(i)); bad++; free(p); continue; }
		for (uint32_t k = 0; k < n; k++)
			if (p[k] != new_byte(i, k)) { printf("p%03u: byte %u is not what was written\n", i, k); bad++; break; }
		free(p);
	}
	for (uint32_t i = 1; i <= whole; i++) {
		snprintf(path, sizeof path, "%s/w%03u", dir, i);
		if (!(p = slurp(path, &n))) continue;
		if (n != WHOLE_SIZE) { printf("w%03u: there, with %zu bytes of %u\n", i, n, WHOLE_SIZE); bad++; }
		for (uint32_t k = 0; k < n; k++)
			if (p[k] != new_byte(i, k)) { printf("w%03u: there, and byte %u is somebody else's\n", i, k); bad++; break; }
		free(p);
	}
	return bad != 0;
}

int main(int argc, char **argv)
{
	if (argc == 7 && !strcmp(argv[1], "check"))
		return check(argv[2], (uint32_t)atoi(argv[3]), (uint32_t)atoi(argv[4]), (uint32_t)atoi(argv[5]), (uint32_t)atoi(argv[6]));
	if (argc != 2 && argc != 5) { fprintf(stderr, "usage: cutpower LOG [IMAGE N SEED] | check DIR WAL DB NEW WHOLE\n"); return 2; }
	size_t len = 0;
	uint8_t *log = slurp(argv[1], &len);
	if (!log) { perror(argv[1]); return 2; }
	uint64_t cut = argc == 5 ? strtoull(argv[3], NULL, 10) : ~0ull, seed = argc == 5 ? strtoull(argv[4], NULL, 10) : 0;
	uint64_t h[3], n = 0, flushed = 0, promise[PROMISES] = { 0 };
	size_t at;
	/* first pass: the writes and flushes before the cut, the last flush among them, the promises */
	for (at = 0; at + sizeof h <= len; ) {
		memcpy(h, log + at, sizeof h);
		if (h[0] != 'M' && n == cut) break;
		at += sizeof h + (h[0] == 'W' ? h[2] : 0);
		if (h[0] == 'M') { if (h[1] < PROMISES) promise[h[1]] = h[2]; continue; }
		n++;
		if (h[0] == 'F') flushed = n;
	}
	if (argc == 2) { printf("%llu\n", (unsigned long long)n); return 0; }
	int fd = open(argv[2], O_WRONLY);
	if (fd < 0) { perror(argv[2]); return 2; }
	uint64_t x = seed * 0x9E3779B97F4A7C15ull + 88172645463325252ull, i = 0;
	for (at = 0; i < n && at + sizeof h <= len; ) {
		memcpy(h, log + at, sizeof h);
		at += sizeof h;
		if (h[0] == 'M') continue;
		i++;
		if (h[0] == 'F') continue;
		for (uint64_t o = 0; o < h[2]; ) {
			uint64_t c = 4096 - (h[1] + o) % 4096;
			if (c > h[2] - o) c = h[2] - o;
			x ^= x << 13; x ^= x >> 7; x ^= x << 17;
			if ((i <= flushed || !seed || (x >> 32 & 1)) && pwrite(fd, log + at + o, c, (off_t)(h[1] + o)) != (ssize_t)c) { perror("write"); return 2; }
			o += c;
		}
		at += h[2];
	}
	if (close(fd)) { perror(argv[2]); return 2; }
	for (int i = 1; i < PROMISES; i++) printf("%llu%c", (unsigned long long)promise[i], i < PROMISES - 1 ? ' ' : '\n');
	return 0;
}
