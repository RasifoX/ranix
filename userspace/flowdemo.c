// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* The only program in the guest of scripts/flowdemo.sh. One process writes a
 * file, fsyncs it, reads it back from the disk and compares it, again and again;
 * another breaks the driver of that disk and moves it out of the kernel and back
 * (docs/DOMAINS.md). A line a second. Every number is measured. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/klog.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PR_RANIX_DOMAIN_TEST 0x52580021
enum { NAMED = 1002, N_BREAK = 0 };      /* include/uapi/domain.h, DOMT_* */
#ifndef DISK
#define DISK    "vda"
#endif
#define STEP    (1 << 20)
#define FILE_MB 64
#define SECONDS 24

static struct { volatile unsigned long wrote, checked; volatile double wait; volatile int stop; } *s;   /* MB, MB, ms */

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6; }
static void ms_sleep(double ms) { if (ms > 0) { struct timespec t = { (long)ms / 1000, (long)ms % 1000 * 1000000 }; nanosleep(&t, NULL); } }

/* MB number i of round r */
static void fill(uint64_t *b, unsigned long r, int i)
{
	uint64_t x = (r << 20 | (uint64_t)i) * 0x9e3779b97f4a7c15ULL + 1;
	for (size_t k = 0; k < STEP / 8; k++) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; b[k] = x; }
}

static int program(void)
{
	static uint64_t b[STEP / 8], got[STEP / 8];
	for (unsigned long r = 0; !s->stop; r++) {
		int f = open("/mnt/file", O_RDWR | O_CREAT | O_TRUNC, 0600);
		if (f < 0) return 1;
		for (int i = 0; i < 2 * FILE_MB; i++) {
			double t = now();
			int k = i % FILE_MB;
			if (i == FILE_MB && (posix_fadvise(f, 0, 0, POSIX_FADV_DONTNEED) || lseek(f, 0, SEEK_SET))) return 1;
			fill(b, r, k);
			if (i < FILE_MB) {
				if (write(f, b, STEP) != STEP || fsync(f)) return 1;
				s->wrote++;
			} else {
				if (read(f, got, STEP) != STEP) return 1;
				if (memcmp(b, got, STEP)) { errno = EILSEQ; return 1; }
				s->checked++;
			}
			if (now() - t > s->wait) s->wait = now() - t;
		}
		if (close(f)) return 1;
	}
	return 0;
}

/* The number after what in the disk's line of /proc/domains, or -1 */
static long domain(const char *what)
{
	static char b[8192];
	int f = open("/proc/domains", O_RDONLY);
	ssize_t n = f < 0 ? 0 : read(f, b, sizeof b - 1);
	if (f >= 0) close(f);
	b[n > 0 ? n : 0] = 0;
	char *at = strstr(b, DISK " runs="), *end = at ? strchr(at, '\n') : NULL;
	if (end) *end = 0;
	at = at ? strstr(at, what) : NULL;
	return at ? atol(at + strlen(what)) : -1;
}

/* MB that came from the disk itself so far (/sys/block/.../stat, the third number: sectors read) */
static unsigned long from_disk(void)
{
	unsigned long v = 0;
	FILE *f = fopen("/sys/block/" DISK "/stat", "r");
	if (f) { if (fscanf(f, "%*u %*u %lu", &v) != 1) v = 0; fclose(f); }
	return v / 2048;
}

/* 1 and what it did in say, or 0 */
static int move(const char *to, char *say, size_t n)
{
	double t = now();
	int f = open("/proc/domains", O_WRONLY), len = (int)strlen(to);
	int ok = f >= 0 && write(f, to, (size_t)len) == len;
	if (f >= 0) close(f);
	snprintf(say, n, "driver moved %s the kernel in %.1f ms", strstr(to, "out") ? "out of" : "back into", now() - t);
	return ok;
}

static int break_it(char *say, size_t n)
{
	struct { char name[24]; uint32_t what, n; } t = { DISK, N_BREAK, 0 };
	long starts = domain(" starts=");
	double t0 = now();
	if (prctl(PR_RANIX_DOMAIN_TEST, NAMED, &t, 0, 0) == 0 || errno != EFAULT) return 0;
	while (domain(" starts=") == starts || domain(" state=running") < 0) {
		if (now() - t0 > 10000) return 0;
		ms_sleep(1);
	}
	snprintf(say, n, "driver BROKEN, started again in %.1f ms", (double)domain(" back_us=") / 1e3);
	return 1;
}

static int demo(void)
{
	static const char *const todo[] = { DISK " out\n", NULL, NULL, DISK " in\n", NULL, NULL };
	int broken = 0, moved = 0, st = 0, ok = 1;
	char say[80];
	if (mount("/dev/" DISK, "/mnt", "ext4", 0, 0) && errno != EBUSY) { perror("mount"); return 0; }
	s = mmap(NULL, sizeof *s, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (s == MAP_FAILED) return 0;
	unsigned long before = from_disk();
	pid_t p = fork();
	if (!p) { int bad = program(); if (bad) printf("the program failed: %s\n", strerror(errno)); fflush(stdout); _exit(bad); }
	double t0 = now();
	for (int i = 0; i < SECONDS && ok; i++) {
		ms_sleep(t0 + 1000.0 * (i + 1) - now());
		const char *to = todo[i % (int)(sizeof todo / sizeof todo[0])];
		ok = to ? move(to, say, sizeof say) : break_it(say, sizeof say);
		if (to) moved++; else broken++;
		printf("%2d s  written %5lu MB  read back and right %5lu MB   %s\n", i + 1, s->wrote, s->checked, ok ? say : "this did not work");
		fflush(stdout);
	}
	s->stop = 1;
	waitpid(p, &st, 0);
	unsigned long came = from_disk() - before;
	ok &= st == 0 && s->checked && s->checked == s->wrote && came >= s->checked;   /* else it was read from memory */
	printf("\ndriver broken %d times, moved %d times\n%lu MB written, %lu MB read back and right (%lu MB came from the disk), longest wait for one MB %.0f ms\n",
	       broken, moved, s->wrote, s->checked, came, s->wait);
	return ok && umount("/mnt") == 0;
}

int main(void)
{
	mount("proc", "/proc", "proc", 0, 0);
	mount("devtmpfs", "/dev", "devtmpfs", 0, 0);
	mount("sysfs", "/sys", "sysfs", 0, 0);
	klogctl(6, NULL, 0);                     /* the kernel's own lines stay in its log */
	puts("\nA program writes a file and reads it back, while the driver of its disk is broken and moved.\n");
	puts(demo() ? "DEMO OK" : "DEMO FAILED");
	fflush(stdout);
	ms_sleep(200);
	sync();
	reboot(RB_POWER_OFF);
	for (;;) pause();
}
