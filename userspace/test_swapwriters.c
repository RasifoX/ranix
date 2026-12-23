/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * Writers that share pages, each with words of its own, while two threads send those
 * pages out to swap. No store of any of them may be lost.
 * Usage: test_swapwriters [SECONDS [WRITERS [PAGES]]]. Prints OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif
#define PG    4096
#define WORDS (PG / sizeof(uint64_t))
#define MOST  64
#define ZRAM  "/dev/zram0"

static volatile uint64_t *mem;
static int pages = 8, writers = 3;
static volatile int stop;
static struct { long rounds, bad, back; } r[16];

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
	syscall(SYS_swapoff, ZRAM);
	put_file("/sys/block/zram0/disksize", "0");
	if (put_file("/sys/block/zram0/disksize", "32M")) return -1;
	int fd = open(ZRAM, O_RDWR);
	if (fd < 0 || pwrite(fd, h, PG, 0) != PG) return -1;
	close(fd);
	return (int)syscall(SYS_swapon, ZRAM, 0);
}

static long vmstat(const char *key)
{
	char line[256];
	long n = -1;
	FILE *f = fopen("/proc/vmstat", "r");
	while (f && fgets(line, sizeof line, f))
		if (!strncmp(line, key, strlen(key)) && line[strlen(key)] == ' ') n = atol(line + strlen(key) + 1);
	if (f) fclose(f);
	return n;
}

static void *writer(void *a)
{
	long t = (long)a;
	uint64_t n[MOST] = { 0 };
	for (; !stop; r[t].rounds++)
		for (int i = 0; i < pages; i++) {
			volatile uint64_t *q = mem + (size_t)i * WORDS + 3 + (size_t)t * 32;
			for (int k = 0; k < 400; k++) {
				uint64_t v = *q;
				if (v != n[i]) { r[t].bad++; if (v < n[i]) r[t].back++; n[i] = v; }
				*q = ++n[i];
			}
		}
	return NULL;
}

static void *sender(void *a)
{
	(void)a;
	while (!stop) madvise((void *)mem, (size_t)pages * PG, MADV_PAGEOUT);
	return NULL;
}

int main(int argc, char **argv)
{
	int secs = argc > 1 ? atoi(argv[1]) : 10;
	if (argc > 2) writers = atoi(argv[2]);
	if (argc > 3) pages = atoi(argv[3]);
	setvbuf(stdout, NULL, _IONBF, 0);
	if (swap_up()) { printf("FAIL swap on " ZRAM ": %s\n", strerror(errno)); return 1; }
	mem = mmap(NULL, (size_t)pages * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	pthread_t th[16], s[2];
	long out = vmstat("pswpout"), rounds = 0, wrong = 0, back = 0;
	for (long t = 0; t < writers; t++) pthread_create(&th[t], NULL, writer, (void *)t);
	for (int t = 0; t < 2; t++) pthread_create(&s[t], NULL, sender, NULL);
	nanosleep(&(struct timespec){ secs, 0 }, NULL);
	stop = 1;
	for (int t = 0; t < 2; t++) pthread_join(s[t], NULL);
	for (int t = 0; t < writers; t++) { pthread_join(th[t], NULL); rounds += r[t].rounds; wrong += r[t].bad; back += r[t].back; }
	out = vmstat("pswpout") - out;
	syscall(SYS_swapoff, ZRAM);
	put_file("/sys/block/zram0/disksize", "0");
	printf("%d writers on %d pages, %d s: %ld rounds, %ld pages out, %ld words wrong (%ld older)\n", writers, pages, secs, rounds, out, wrong, back);
	puts(wrong ? "FAIL" : "OK");
	return wrong != 0;
}
