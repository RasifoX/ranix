/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The host half of the ext2.c harness: the image file, memory, the clock, the
 * log. kstubs.c calls these; scenario.c holds main's work.
 *   ext4rw IMAGE MODE   MODE: csum (expects rw, htree names refused),
 *                       plain (expects rw, htree index dropped), ro (expects ro),
 *                       linux (as csum, on a disk Linux mounted), mountonly (a
 *                       mount that must replay the log, one change, unmount)
 *   EXT4RW_CRASH=n      end the run at the n-th commit, half written home
 *   EXT4RW_BADAT=byte   writes that cover this byte of the image fail
 *   EXT4RW_LOG=FILE     every write, flush and promise in order, for cutpower.c */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>

static int img_fd = -1;
static uint64_t img_size;
static int quiet_log;
static FILE *wlog;

int ext4rw_scenario(uint64_t sectors, int mode);

void *host_alloc(uint64_t bytes, uint64_t align)
{
	void *p = NULL;
	if (posix_memalign(&p, align < sizeof(void *) ? sizeof(void *) : align, bytes)) return NULL;
	return p;
}

void host_free(void *p) { free(p); }

/* EXT4RW_LOG: (kind, a, b), a write's bytes after it. 'W' offset length, 'F' a
 * flush, 'M' stage's own numbers: what an fsync that returned has promised */
static void log_rec(uint64_t kind, uint64_t a, uint64_t b, const void *data, uint64_t n)
{
	uint64_t h[3] = { kind, a, b };
	if (!wlog) return;
	if (fwrite(h, sizeof h, 1, wlog) != 1 || (n && fwrite(data, n, 1, wlog) != 1)) { perror("EXT4RW_LOG"); exit(3); }
}
static uint64_t unflushed;   /* writes since the last flush */
static int      early;
void host_flush(void) { unflushed = 0; log_rec('F', 0, 0, NULL, 0); }
void host_mark(uint64_t a, uint64_t b) { log_rec('M', a, b, NULL, 0); }

/* Whether a commit has filled the log to its last block: the superblock written
 * after it has the next one start at the log's first block, or (damage) past the end. */
static int committed, log_full;
static uint32_t be32_at(const uint8_t *b) { return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3]; }
static void log_watch(const uint8_t *b)
{
	if (be32_at(b) != 0xC03B3998u) return;
	uint32_t type = be32_at(b + 4), len = be32_at(b + 16), first = be32_at(b + 20), start = be32_at(b + 28);
	if (type == 2) {
		committed = 1;
		/* What it commits, contents too, must be there before it. No cut shows this
		 * by chance: a log without some of its blocks fails its checksums. */
		if (unflushed && !early++) printf("FAIL: a commit block goes to the disk with %llu writes before it not flushed\n", (unsigned long long)unflushed);
	}
	if (type != 4) return;
	if (committed && (start == first || start >= len)) log_full = 1;
	committed = 0;
}
int host_log_full(void) { return log_full; }

/* The power goes: the run ends here, nothing more written, nothing unmounted. */
void host_power_off(int failed)
{
	if (wlog && fclose(wlog)) { perror("EXT4RW_LOG"); exit(2); }
	exit(failed || early ? 1 : 0);
}

int host_io(int write, uint64_t off, void *buf, uint64_t len)
{
	if (off + len > img_size) return -5;
	const char *bad = write ? getenv("EXT4RW_BADAT") : NULL;
	if (bad && strtoull(bad, NULL, 10) - off < len) return -5;
	if (write) {
		log_watch(buf);
		unflushed++;
		log_rec('W', off, len, buf, len);
	}
	ssize_t r = write ? pwrite(img_fd, buf, len, (off_t)off) : pread(img_fd, buf, len, (off_t)off);
	return r == (ssize_t)len ? 0 : -5;
}

void host_vlog(const char *fmt, va_list ap)
{
	if (quiet_log) return;
	fputs("  kernel: ", stdout);
	vprintf(fmt, ap);
}

void host_now(int64_t *s, int64_t *ns)
{
	struct timespec t;
	clock_gettime(CLOCK_REALTIME, &t);
	*s = t.tv_sec;
	*ns = t.tv_nsec;
}

void host_die(const char *why)
{
	fprintf(stderr, "ext4rw: %s\n", why);
	exit(2);
}

void host_say(const char *msg) { fputs(msg, stdout); fflush(stdout); }

/* EXT4RW_CRASH=n: stop at the n-th commit's in-place writes (0: never) */
int host_crash_after(void)
{
	const char *e = getenv("EXT4RW_CRASH");
	return e ? atoi(e) : 0;
}

/* ---- extents.c: the stage, and the models of the files between stages ---- */
static const char *stage_name = "";

const char *host_stage(void) { return stage_name; }
int host_noext(void) { return getenv("EXT4RW_NOEXT") != NULL; }

/* EXT4RW_MODELDIR/name: -1 if there is none, else the size and the bytes */
long host_model_load(const char *name, void **data)
{
	const char *dir = getenv("EXT4RW_MODELDIR");
	char path[512];
	if (!dir) return -1;
	snprintf(path, sizeof path, "%s/%s", dir, name);
	int fd = open(path, O_RDONLY);
	if (fd < 0) return -1;
	off_t n = lseek(fd, 0, SEEK_END);
	void *p = malloc(n ? (size_t)n : 1);
	if (!p || pread(fd, p, (size_t)n, 0) != n) { close(fd); free(p); return -1; }
	close(fd);
	*data = p;
	return (long)n;
}

int host_model_save(const char *name, const void *data, size_t size)
{
	const char *dir = getenv("EXT4RW_MODELDIR");
	char path[512];
	if (!dir) return 0;
	snprintf(path, sizeof path, "%s/%s", dir, name);
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) return -1;
	int r = (size && write(fd, data, size) != (ssize_t)size) ? -1 : 0;
	return close(fd) || r ? -1 : 0;
}

int main(int argc, char **argv)
{
	if (argc != 3) { fprintf(stderr, "usage: %s IMAGE csum|plain|ro|linux|mountonly|ext:STAGE|attr:STAGE\n", argv[0]); return 2; }
	if (!strncmp(argv[2], "ext:", 4)) { stage_name = argv[2] + 4; argv[2] = "ext"; }
	if (!strncmp(argv[2], "attr:", 5)) { stage_name = argv[2] + 5; argv[2] = "attr"; }
	int mode = !strcmp(argv[2], "attr") ? 7 : !strcmp(argv[2], "ext") ? 6 :!strcmp(argv[2], "csum") ? 0 : !strcmp(argv[2], "plain") ? 1 : !strcmp(argv[2], "ro") ? 2 :
	           !strcmp(argv[2], "linux") ? 3 : !strcmp(argv[2], "mountonly") ? 4 : !strcmp(argv[2], "badlog") ? 5 :
	           !strcmp(argv[2], "askro") ? 8 : !strcmp(argv[2], "askro-fixed") ? 9 : -1;
	if (mode < 0) { fprintf(stderr, "ext4rw: mode %s?\n", argv[2]); return 2; }
	img_fd = open(argv[1], O_RDWR);
	if (img_fd < 0) { perror(argv[1]); return 2; }
	img_size = (uint64_t)lseek(img_fd, 0, SEEK_END);
	quiet_log = getenv("EXT4RW_QUIET") != NULL;
	if (getenv("EXT4RW_LOG") && !(wlog = fopen(getenv("EXT4RW_LOG"), "w"))) { perror("EXT4RW_LOG"); return 2; }
	int r = ext4rw_scenario(img_size / 512, mode) || early;
	if (wlog && fclose(wlog)) { perror("EXT4RW_LOG"); return 2; }
	if (fsync(img_fd)) r = 1;
	close(img_fd);
	return r;
}
