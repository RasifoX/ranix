/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * A thread's rseq area may be out on swap when the kernel has to write the CPU
 * number into it on the way back to user mode: the page is read in, as Linux
 * does, and the thread goes on. Sends the area's page out, sleeps (so the
 * thread is switched out and back) and checks cpu_id, 200 times; then the same
 * with a signal handler. Needs root and /dev/zram0. Prints FAIL lines, then OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS_rseq
#if defined(__x86_64__)
#define SYS_rseq 334
#else
#define SYS_rseq 293
#endif
#endif
#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif
#define PG 4096
#define SIG 0x53053053u
#define ZRAM "/dev/zram0"

struct area { uint32_t cpu_id_start, cpu_id; uint64_t rseq_cs; uint32_t flags, node_id, mm_cid, pad; };

/* glibc's own area, when it registered one (absent with musl) */
extern const ptrdiff_t __rseq_offset __attribute__((weak));
extern const unsigned int __rseq_size __attribute__((weak));

static volatile int hits;
static void on_sig(int s) { (void)s; hits++; }

static int put_file(const char *p, const char *s)
{
	int fd = open(p, O_WRONLY);
	if (fd < 0) return -1;
	ssize_t r = write(fd, s, strlen(s));
	close(fd);
	return r < 0 ? -1 : 0;
}

static int swap_up(void)
{
	static uint8_t h[PG];
	uint32_t v = 1, last = (16u << 20) / PG - 1;
	memcpy(h + 1024, &v, 4);
	memcpy(h + 1028, &last, 4);
	memcpy(h + PG - 10, "SWAPSPACE2", 10);
	put_file("/sys/block/zram0/disksize", "0");
	if (put_file("/sys/block/zram0/disksize", "16M")) return -1;
	int fd = open(ZRAM, O_RDWR);
	if (fd < 0 || pwrite(fd, h, PG, 0) != PG) return -1;
	close(fd);
	return (int)syscall(SYS_swapon, ZRAM, 0);
}

/* is the page out? its pagemap entry has bit 62 */
static int is_out(void *p)
{
	uint64_t e = 0;
	int fd = open("/proc/self/pagemap", O_RDONLY);
	if (fd < 0 || pread(fd, &e, 8, (off_t)((uintptr_t)p / PG * 8)) != 8) e = 0;
	close(fd);
	return (int)(e >> 62 & 1);
}

static void child(void)
{
	struct area *a = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (&__rseq_size && __rseq_size)
		syscall(SYS_rseq, (char *)__builtin_thread_pointer() + __rseq_offset, 32, 1, SIG);
	signal(SIGALRM, on_sig);
	a->cpu_id = ~0u;
	if (syscall(SYS_rseq, a, 32, 0, SIG)) { printf("FAIL rseq: %s\n", strerror(errno)); _exit(1); }
	int out = 0;
	struct timespec ms = { 0, 1000000 };
	for (int i = 0; i < 200; i++) {
		madvise(a, PG, MADV_PAGEOUT);
		out += is_out(a);
		if (i & 1) {
			timer_t t;
			struct itimerspec it = { { 0, 0 }, { 0, 500000 } };
			timer_create(CLOCK_MONOTONIC, NULL, &t);
			timer_settime(t, 0, &it, NULL);
			nanosleep(&(struct timespec){ 0, 5000000 }, NULL);
			timer_delete(t);
		} else nanosleep(&ms, NULL);
		unsigned c = ~0u;
		syscall(SYS_getcpu, &c, NULL, NULL);
		if (a->cpu_id > 4096) { printf("FAIL round %d: cpu_id %u\n", i, a->cpu_id); _exit(1); }
	}
	if (!out) { printf("FAIL the page never went out\n"); _exit(1); }
	if (hits < 90) { printf("FAIL %d signals of 100\n", hits); _exit(1); }
	_exit(0);
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	if (swap_up()) { printf("FAIL swap on " ZRAM ": %s\n", strerror(errno)); return 1; }
	int st, bad = 0;
	pid_t p = fork();
	if (p == 0) child();
	waitpid(p, &st, 0);
	if (WIFSIGNALED(st)) { printf("FAIL killed by signal %d\n", WTERMSIG(st)); bad = 1; }
	else if (WEXITSTATUS(st)) bad = 1;
	syscall(SYS_swapoff, ZRAM);
	put_file("/sys/block/zram0/disksize", "0");
	puts(bad ? "FAIL" : "OK");
	return bad;
}
