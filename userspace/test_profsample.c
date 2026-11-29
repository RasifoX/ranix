// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* The tick sampler (/dev/prof) runs on a busy machine without taking it down.
 * It names each sample's caller by reading the interrupted stack; a frame
 * pointer that pointed one slot past a stack's top made it read the guard page
 * and the kernel panicked (bare Casper rebooted, KVM bench under BENCH_PROF,
 * 11-30). Samples 3 s while every CPU switches between tasks, forks and sits in
 * the kernel, then reads the samples back: some were taken, each has a rip.
 * OK. A kernel without /dev/prof passes. */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef struct { uint64_t rip, caller; uint32_t pid, cpu; } sample_t;

static void ctl(int fd, char c) { if (write(fd, &c, 1) != 1) { puts("FAIL write /dev/prof"); exit(1); } }

static void churn(int secs)
{
	time_t end = time(0) + secs;
	int p[2];
	char c = 0;
	if (pipe(p)) _exit(1);
	while (time(0) < end) {
		pid_t k = fork();
		if (k == 0) { write(p[1], &c, 1); _exit(0); }
		if (k > 0) { read(p[0], &c, 1); waitpid(k, 0, 0); }
		close(open("/proc/self/stat", O_RDONLY));
		usleep(100);
	}
	_exit(0);
}

int main(void)
{
	int fd = open("/dev/prof", O_RDWR);
	if (fd < 0 && (errno == ENOENT || errno == ENXIO)) { puts("no /dev/prof"); puts("OK"); return 0; }
	if (fd < 0) { printf("FAIL open /dev/prof errno %d\n", errno); return 1; }
	long n = sysconf(_SC_NPROCESSORS_ONLN);
	if (n < 1) n = 1;
	ctl(fd, '1');
	for (long i = 0; i < 2 * n; i++) if (fork() == 0) churn(3);
	while (wait(0) > 0) ;
	ctl(fd, '0');
	static sample_t s[1 << 16];
	lseek(fd, 0, SEEK_SET);
	ssize_t r, got = 0;
	while ((r = read(fd, (char *)s + got, sizeof s - (size_t)got)) > 0) got += r;
	long ns = got / (ssize_t)sizeof(sample_t);
	if (ns < 100) { printf("FAIL only %ld samples\n", ns); return 1; }
	for (long i = 0; i < ns; i++)
		if (!s[i].rip) { printf("FAIL sample %ld has no rip\n", i); return 1; }
	printf("%ld samples\nOK\n", ns);
	return 0;
}
