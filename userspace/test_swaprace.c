/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * No store is lost while the page it goes to is sent out to swap. Four threads count
 * in 16 pages each, 64 times in a page before they go on to the next, and find there
 * what they wrote last; two more send all of those pages out (MADV_PAGEOUT) as fast as
 * they can, so that a page one of them has in hand comes back in, is stored to and goes
 * out again through the other. Then the four fill 512 pages, give them up
 * (MADV_DONTNEED) and find zeros, sent out all the while. Afterwards no slot stays in
 * use. Needs root and /dev/zram0; with one CPU nothing can go wrong. FAIL lines, then OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif
#define PG      4096
#define WORDS   (PG / sizeof(uint64_t))
#define WRITERS 4
#define MOST    512                 /* pages of a thread */
#define ZRAM    "/dev/zram0"
#define ZSIZE   "/sys/block/zram0/disksize"

static uint64_t *mem;
static size_t pages;                /* of each thread, in this part */
static volatile int stop;
static struct { long rounds, bad; } r[WRITERS];
static int bad;

static int put_file(const char *p, const char *s)
{
	int fd = open(p, O_WRONLY);
	if (fd < 0) return -1;
	ssize_t n = write(fd, s, strlen(s));
	close(fd);
	return n < 0 ? -1 : 0;
}

static int swap_up(void)
{
	static uint8_t h[PG];
	uint32_t v = 1, last = (32u << 20) / PG - 1;
	memcpy(h + 1024, &v, 4);
	memcpy(h + 1028, &last, 4);
	memcpy(h + PG - 10, "SWAPSPACE2", 10);
	put_file("/sys/block/zram0/reset", "1");
	if (put_file(ZSIZE, "32M")) return -1;
	int fd = open(ZRAM, O_RDWR);
	if (fd < 0 || pwrite(fd, h, PG, 0) != PG) return -1;
	close(fd);
	return (int)syscall(SYS_swapon, ZRAM, 0);
}

/* the number after key in a file: /proc/vmstat's counter, /proc/swaps' third column */
static long number(const char *path, const char *key, int skip)
{
	char line[256];
	long n = -1;
	FILE *f = fopen(path, "r");
	while (f && fgets(line, sizeof line, f)) {
		if (strncmp(line, key, strlen(key))) continue;
		char *s = line + strlen(key);
		for (; skip > 0; skip--) { s += strspn(s, " \t"); s += strcspn(s, " \t"); }
		sscanf(s, " %ld", &n);
	}
	if (f) fclose(f);
	return n;
}

static void *writer(void *a)
{
	long t = (long)a;
	uint64_t *p = mem + (size_t)t * pages * WORDS, n[MOST] = { 0 };
	for (; !stop; r[t].rounds++)
		for (size_t i = 0; i < pages; i++) {
			volatile uint64_t *q = p + i * WORDS + 3;
			for (int k = 0; k < 64; k++) {
				if (*q != n[i]) { r[t].bad++; n[i] = *q; }
				*q = ++n[i];
			}
		}
	return NULL;
}

static void *dropper(void *a)
{
	long t = (long)a;
	uint64_t *p = mem + (size_t)t * pages * WORDS;
	for (uint64_t n = 1; !stop; n++, r[t].rounds++) {
		for (size_t i = 0; i < pages; i++) p[i * WORDS + 7] = n + i;
		for (size_t i = 0; i < pages; i++) if (p[i * WORDS + 7] != n + i) r[t].bad++;
		if (madvise(p, pages * PG, MADV_DONTNEED)) r[t].bad++;
		for (size_t i = 0; i < pages; i++) if (p[i * WORDS + 7] != 0) r[t].bad++;
	}
	return NULL;
}

static void *sender(void *a)
{
	(void)a;
	while (!stop) madvise(mem, WRITERS * pages * PG, MADV_PAGEOUT);
	return NULL;
}

static void race(const char *name, void *(*work)(void *), size_t each, int seconds)
{
	pthread_t th[WRITERS], s[2];
	long out = number("/proc/vmstat", "pswpout", 0), rounds = 0, wrong = 0;
	stop = 0;
	pages = each;
	memset(r, 0, sizeof r);
	for (long t = 0; t < WRITERS; t++) pthread_create(&th[t], NULL, work, (void *)t);
	for (int t = 0; t < 2; t++) pthread_create(&s[t], NULL, sender, NULL);
	nanosleep(&(struct timespec){ seconds, 0 }, NULL);
	stop = 1;
	for (int t = 0; t < 2; t++) pthread_join(s[t], NULL);
	for (int t = 0; t < WRITERS; t++) { pthread_join(th[t], NULL); rounds += r[t].rounds; wrong += r[t].bad; }
	out = number("/proc/vmstat", "pswpout", 0) - out;
	printf("%s: %ld rounds, %ld pages out\n", name, rounds, out);
	if (wrong) { printf("FAIL %s: %ld words were not what was stored\n", name, wrong); bad = 1; }
	if (out < 1000) { printf("FAIL %s: only %ld pages went out\n", name, out); bad = 1; }
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	if (swap_up()) { printf("FAIL swap on " ZRAM ": %s\n", strerror(errno)); return 1; }
	const size_t size = WRITERS * (size_t)MOST * PG;
	mem = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (mem == MAP_FAILED) { printf("FAIL mmap: %s\n", strerror(errno)); return 1; }
	race("write", writer, 16, 3);
	race("drop", dropper, MOST, 2);
	munmap(mem, size);
	long used = -1;
	/* Linux keeps 64 free slots for each CPU counted as used */
	for (int i = 0; i < 20 && (used = number("/proc/swaps", ZRAM, 2)) > 4096; i++) nanosleep(&(struct timespec){ 0, 100000000 }, NULL);
	if (used < 0 || used > 4096) { printf("FAIL %ld KB of swap in use with nothing out\n", used); bad = 1; }
	if (syscall(SYS_swapoff, ZRAM)) { printf("FAIL swapoff: %s\n", strerror(errno)); bad = 1; }
	put_file("/sys/block/zram0/reset", "1");
	puts(bad ? "FAIL" : "OK");
	return bad;
}
