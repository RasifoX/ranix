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
 *   EXT4RW_CRASH=n      end the run at the n-th commit, half written home */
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

int ext4rw_scenario(uint64_t sectors, int mode);

void *host_alloc(uint64_t bytes, uint64_t align)
{
	void *p = NULL;
	if (posix_memalign(&p, align < sizeof(void *) ? sizeof(void *) : align, bytes)) return NULL;
	return p;
}

void host_free(void *p) { free(p); }

int host_io(int write, uint64_t off, void *buf, uint64_t len)
{
	if (off + len > img_size) return -5;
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

int main(int argc, char **argv)
{
	if (argc != 3) { fprintf(stderr, "usage: %s IMAGE csum|plain|ro|linux|mountonly\n", argv[0]); return 2; }
	int mode = !strcmp(argv[2], "csum") ? 0 : !strcmp(argv[2], "plain") ? 1 : !strcmp(argv[2], "ro") ? 2 :
	           !strcmp(argv[2], "linux") ? 3 : !strcmp(argv[2], "mountonly") ? 4 : !strcmp(argv[2], "badlog") ? 5 : -1;
	if (mode < 0) { fprintf(stderr, "ext4rw: mode %s?\n", argv[2]); return 2; }
	img_fd = open(argv[1], O_RDWR);
	if (img_fd < 0) { perror(argv[1]); return 2; }
	img_size = (uint64_t)lseek(img_fd, 0, SEEK_END);
	quiet_log = getenv("EXT4RW_QUIET") != NULL;
	int r = ext4rw_scenario(img_size / 512, mode);
	if (fsync(img_fd)) r = 1;
	close(img_fd);
	return r;
}
