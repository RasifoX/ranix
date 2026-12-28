/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A child has the memory its parent had, also while the pages of some file are taken out
 * of every mapping: here another process fills holes in a file it has mapped, again and
 * again. What a program wrote to the last page of its .data, which exec made before the
 * program ran, came out as the program's file has it in one child of a few hundred.
 * test_forkdata [DIR]: a directory on a disk with blocks of 4096 bytes; the program runs from there, for only a
 * disk's files give their pages to mappings that can lose them. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define FILE_PAGES 128      /* small: the test disk has 4 MB */
static volatile int first[1024] = { 1 };
static volatile int last[16] __attribute__((section(".data1"))) = { 2 };   /* the end of .data, whatever libc has there */
extern char edata[];
#define PAGE_OF(p) ((unsigned long)(p) / 4096)
static volatile int bss[4096];

/* zeros read through a mapping, then written over: the mapping has to let go of them */
static void holes(const char *dir, int k)
{
	char path[256];
	snprintf(path, sizeof path, "%s/forkdata-file%d", dir, k);
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	unlink(path);
	if (fd < 0) _exit(1);
	for (;;) {
		if (ftruncate(fd, 0) || ftruncate(fd, FILE_PAGES * 4096)) _exit(1);
		volatile char *m = mmap(NULL, FILE_PAGES * 4096, PROT_READ, MAP_SHARED, fd, 0);
		if (m == MAP_FAILED) _exit(1);
		for (int i = 0; i < FILE_PAGES; i++) {
			(void)m[i * 4096];
			if (pwrite(fd, "x", 1, i * 4096L) != 1) _exit(1);
			if (m[i * 4096] != 'x') _exit(2);
		}
		munmap((void *)m, FILE_PAGES * 4096);
	}
}

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	char me[256];
	snprintf(me, sizeof me, "%s/forkdata-prog", dir);
	if (argc < 3) {
		static char b[65536];
		int in = open("/proc/self/exe", O_RDONLY), out = open(me, O_WRONLY | O_CREAT | O_TRUNC, 0755);
		ssize_t k;
		if (in < 0 || out < 0) { printf("FAIL %s: %s\n", me, strerror(errno)); return 1; }
		while ((k = read(in, b, sizeof b)) > 0) if (write(out, b, (size_t)k) != k) { printf("FAIL copy\n"); return 1; }
		close(out);
		execl(me, "forkdata", dir, "there", (char *)0);
		printf("FAIL exec %s: %s\n", me, strerror(errno));
		return 1;
	}
	unlink(me);
	if (PAGE_OF(last + 15) != PAGE_OF((unsigned long)edata - 1)) { printf("FAIL last[] is not in the last page of .data\n"); return 1; }
	for (int i = 0; i < 1024; i++) first[i] = last[i % 16] = 7000 + i;
	bss[0] = 77;
	argv[0][0] = 'T';               /* the page of the arguments */
	pid_t h[2];
	for (int k = 0; k < 2; k++) if (!(h[k] = fork())) holes(dir, k);
	int wrong = 0, n = 0;
	time_t end = time(NULL) + 6;
	for (; n < 20000 && time(NULL) < end; n++) {
		pid_t p = fork();
		if (p < 0) { printf("FAIL fork: %s\n", strerror(errno)); wrong++; break; }
		if (!p) {
			int bad = bss[0] != 77 || argv[0][0] != 'T';
			for (int i = 0; i < 1024; i++) bad |= first[i] != 7000 + i || last[i % 16] != 7000 + 1008 + i % 16;
			_exit(bad ? 3 : 0);
		}
		int st;
		if (waitpid(p, &st, 0) != p) { printf("FAIL wait\n"); wrong++; break; }
		wrong += st != 0;
	}
	for (int k = 0; k < 2; k++) {
		int st;
		if (waitpid(h[k], &st, WNOHANG) == h[k]) printf("FAIL the writer ended with %x\n", st), wrong++;
		else { kill(h[k], SIGKILL); waitpid(h[k], &st, 0); }
	}
	if (wrong) printf("FAIL %d of %d children had other memory than their parent\n", wrong, n);
	else puts("OK");
	return wrong != 0;
}
