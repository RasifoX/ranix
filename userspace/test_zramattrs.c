/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* zram's files in /sys/block/zram0, all that Linux's zram has: the tools that
 * set up compressed swap at boot (Fedora's and CachyOS's zram-generator, zramctl)
 * write mem_limit and reset, and read initstate and mm_stat's nine columns. On
 * Ranix only disksize, comp_algorithm and mm_stat were there, so the setup
 * service failed at the first missing one and the machine ran without swap.
 * Checks the names and modes, the life of a device (sized once, busy while open,
 * empty after reset), the memory limit (a write past it fails and is counted,
 * what was stored stays) and the counters. Root only, on a zram0 without a size;
 * leaves it so. Prints OK, SKIP or FAIL. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define DIR0 "/sys/block/zram0/"
#define PG   4096
#define NPG  1024      /* 4 MB of noise against a limit of 1 MB */

static int bad;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); putchar('\n'); bad++; } } while (0)

static int put(const char *name, const char *v)
{
	char p[128];
	snprintf(p, sizeof p, DIR0 "%s", name);
	int fd = open(p, O_WRONLY);
	if (fd < 0) return -errno;
	int r = write(fd, v, strlen(v)) == (ssize_t)strlen(v) ? 0 : -errno;
	close(fd);
	return r;
}

static const char *get(const char *name)
{
	static char buf[4][256];
	static int k;
	char p[128], *b = buf[k++ & 3];
	snprintf(p, sizeof p, DIR0 "%s", name);
	int fd = open(p, O_RDONLY);
	ssize_t n = fd < 0 ? -1 : read(fd, b, sizeof buf[0] - 1);
	if (n < 0) n = snprintf(b, sizeof buf[0], "(%s)", strerror(errno));
	b[n] = 0;
	if (fd >= 0) close(fd);
	return b;
}

/* Column col of a file of numbers, -1 when it is not there */
static long long column(const char *name, int col)
{
	const char *s = get(name);
	char *e;
	for (int i = 0;; i++) {
		long long v = strtoll(s, &e, 10);
		if (e == s) return -1;
		if (i == col) return v;
		s = e;
	}
}
enum { MM_ORIG, MM_COMPR, MM_USED, MM_LIMIT, MM_USED_MAX, MM_SAME, MM_COMPACTED, MM_HUGE, MM_HUGE_EVER, MM_COLS };

static void names(void)
{
	static const struct { const char *name; int mode; } want[] = {
		{ "disksize", 0644 }, { "initstate", 0444 }, { "reset", 0200 }, { "comp_algorithm", 0644 },
		{ "max_comp_streams", 0644 }, { "mem_limit", 0200 }, { "mem_used_max", 0200 },
		{ "compact", 0200 }, { "io_stat", 0444 }, { "mm_stat", 0444 }, { "debug_stat", 0444 },
	};
	for (unsigned i = 0; i < sizeof want / sizeof want[0]; i++) {
		char p[128];
		struct stat st;
		snprintf(p, sizeof p, DIR0 "%s", want[i].name);
		int gone = stat(p, &st);
		if (gone && !strcmp(want[i].name, "max_comp_streams")) continue;   /* Linux 7 dropped it: it did nothing for years */
		if (gone) { CHECK(0, "%s: %s", want[i].name, strerror(errno)); continue; }
		CHECK((st.st_mode & 07777) == (mode_t)want[i].mode, "%s has mode %o, want %o", want[i].name,
		      st.st_mode & 07777, want[i].mode);
		int seen = 0;
		DIR *d = opendir(DIR0);
		for (struct dirent *e; d && (e = readdir(d));) seen += !strcmp(e->d_name, want[i].name);
		if (d) closedir(d);
		CHECK(seen == 1, "%s is listed %d times", want[i].name, seen);
	}
}

static void without_size(void)
{
	CHECK(!strcmp(get("initstate"), "0\n"), "initstate of an empty device: %s", get("initstate"));
	CHECK(put("compact", "1") == -EINVAL, "compact without a size: %d, want EINVAL", put("compact", "1"));
	int word = put("mem_limit", "much");   /* no limit to Linux 6.1, refused by later ones */
	CHECK(word == -EINVAL || word == 0, "a word in mem_limit: %d", word);
	CHECK(put("mem_used_max", "7") == -EINVAL, "mem_used_max takes 7: %d", put("mem_used_max", "7"));
	CHECK(put("reset", "0") == -EINVAL, "reset takes 0: %d", put("reset", "0"));
	if (!access(DIR0 "max_comp_streams", F_OK)) {
		CHECK(atoi(get("max_comp_streams")) >= 1, "max_comp_streams: %s", get("max_comp_streams"));
		CHECK(put("max_comp_streams", "2") == 0, "max_comp_streams refuses 2: %d", put("max_comp_streams", "2"));
	}
	CHECK(column("mm_stat", MM_COLS - 1) == 0 && column("mm_stat", MM_COLS) == -1, "mm_stat of an empty device: %s", get("mm_stat"));
	CHECK(column("io_stat", 3) == 0 && column("io_stat", 4) == -1, "io_stat of an empty device: %s", get("io_stat"));
	CHECK(!strncmp(get("debug_stat"), "version: ", 9), "debug_stat: %s", get("debug_stat"));
}

/* A zero page, a page of text and pages of noise, then noise past the limit */
static void limited(int fd, unsigned char *pg)
{
	memset(pg, 0, PG);
	CHECK(pwrite(fd, pg, PG, 0) == PG, "a zero page: %s", strerror(errno));
	for (int i = 0; i < PG; i++) pg[i] = (unsigned char)"compressed swap "[i % 16];
	CHECK(pwrite(fd, pg, PG, PG) == PG, "a page of text: %s", strerror(errno));
	CHECK(column("mm_stat", MM_ORIG) == 2 * PG && column("mm_stat", MM_SAME) == 1, "mm_stat after two pages: %s", get("mm_stat"));
	CHECK(column("mm_stat", MM_COMPR) > 0 && column("mm_stat", MM_COMPR) < PG / 2, "a page of text did not shrink: %s", get("mm_stat"));

	int wrote = 0, err = 0;
	srandom(1);
	for (int n = 2; n < NPG && !err; n++) {
		for (int i = 0; i < PG / 4; i++) ((unsigned *)pg)[i] = (unsigned)random() ^ (unsigned)random() << 16;
		((unsigned *)pg)[0] = (unsigned)n;
		if (pwrite(fd, pg, PG, (off_t)n * PG) == PG) wrote++;
		else err = errno;
	}
	CHECK(err == EIO, "%d pages of noise into 1 MB: %s, want EIO", wrote, err ? strerror(err) : "no error");
	CHECK(wrote > 100 && wrote <= 256, "the limit of 1 MB let %d pages in", wrote);
	CHECK(column("io_stat", 1) >= 1, "failed_writes after a refused write: %s", get("io_stat"));
	CHECK(column("mm_stat", MM_LIMIT) == 1 << 20, "mem_limit in mm_stat: %s", get("mm_stat"));
	CHECK(column("mm_stat", MM_USED) <= 1 << 20, "more memory in use than the limit: %s", get("mm_stat"));
	CHECK(column("mm_stat", MM_USED_MAX) >= column("mm_stat", MM_USED), "the highest use is below the use: %s", get("mm_stat"));
	CHECK(column("mm_stat", MM_HUGE) == wrote && column("mm_stat", MM_HUGE_EVER) >= wrote, "%d pages of noise: %s", wrote, get("mm_stat"));

	CHECK(pread(fd, pg, PG, (off_t)(wrote + 1) * PG) == PG && ((unsigned *)pg)[0] == (unsigned)wrote + 1, "the last page under the limit is lost");
	CHECK(put("mem_limit", "0") == 0, "lift the limit");
	memset(pg, 0x5a, PG);
	pg[7] = 1;
	CHECK(pwrite(fd, pg, PG, (off_t)(wrote + 2) * PG) == PG, "a write after the limit is gone: %s", strerror(errno));
}

/* The highest use falls to the present one when 0 is written */
static void highest_use(int fd, unsigned char *pg)
{
	memset(pg, 0, PG);
	for (int n = 2; n < 200; n++) if (pwrite(fd, pg, PG, (off_t)n * PG) != PG) { CHECK(0, "zero page %d: %s", n, strerror(errno)); break; }
	CHECK(put("compact", "1") == 0, "compact: %d", put("compact", "1"));
	long long max = column("mm_stat", MM_USED_MAX), now = column("mm_stat", MM_USED);
	CHECK(now < max, "use did not fall below the highest: %s", get("mm_stat"));
	CHECK(put("mem_used_max", "0") == 0, "mem_used_max: %d", put("mem_used_max", "0"));
	CHECK(column("mm_stat", MM_USED_MAX) == column("mm_stat", MM_USED), "after mem_used_max 0: %s", get("mm_stat"));
}

int main(void)
{
	if (access(DIR0 "disksize", F_OK)) { puts("SKIP no zram0"); return 0; }
	if (atoll(get("disksize"))) { puts("SKIP zram0 is in use"); return 0; }
	names();
	if (bad) return 1;
	without_size();

	unsigned char *pg = aligned_alloc(PG, PG);
	CHECK(put("mem_limit", "1M\n") == 0, "mem_limit 1M: %d", put("mem_limit", "1M\n"));
	CHECK(put("disksize", "16M") == 0, "disksize 16M");
	CHECK(!strcmp(get("initstate"), "1\n") && atoll(get("disksize")) == 16 << 20, "sized: initstate %s disksize %s", get("initstate"), get("disksize"));
	CHECK(put("disksize", "32M") == -EBUSY && atoll(get("disksize")) == 16 << 20, "a second size: %d, want EBUSY", put("disksize", "32M"));

	int fd = open("/dev/zram0", O_RDWR | O_DIRECT);
	if (fd < 0) CHECK(0, "/dev/zram0: %s", strerror(errno));
	else {
		limited(fd, pg);
		highest_use(fd, pg);
		CHECK(put("reset", "1") == -EBUSY, "reset while open: %d, want EBUSY", put("reset", "1"));
		close(fd);
	}
	CHECK(put("reset", "1") == 0, "reset: %d", put("reset", "1"));
	CHECK(!strcmp(get("initstate"), "0\n") && !atoll(get("disksize")), "after reset: initstate %s disksize %s", get("initstate"), get("disksize"));
	CHECK(column("mm_stat", MM_ORIG) == 0 && column("mm_stat", MM_LIMIT) == 0 && column("io_stat", 1) == 0,
	      "after reset: mm_stat %s io_stat %s", get("mm_stat"), get("io_stat"));
	if (bad) return 1;
	puts("OK");
	return 0;
}
