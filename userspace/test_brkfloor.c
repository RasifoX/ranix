/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The break cannot go below where the heap starts: brk to a lower address
 * (the program's data, its code, page zero) is refused and returns the
 * current break, and the program's own data stays mapped (Linux: brk below
 * mm->start_brk). Down to the start itself is allowed, in a fork and after a
 * fork too. The start is /proc/self/stat field 47 (start_brk): a C library
 * may have moved the break before main (static glibc takes its TLS block
 * there), so the break at entry is only the start under musl, and the test
 * gives back no more than it took. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#define PG 4096UL
static uintptr_t kbrk(uintptr_t a) { return (uintptr_t)syscall(SYS_brk, a); }
static volatile int data_word = 0x5a5a;   /* in .data, below the heap */
static uintptr_t floor_;                  /* start_brk: the lowest break allowed */
static uintptr_t entry_;                  /* the break at main, at or above it */

/* field 47 of /proc/self/stat; 0 when it cannot be read */
static uintptr_t start_brk(void)
{
	char b[1024];   /* read(2), not stdio: its buffer would come from the heap */
	int fd = open("/proc/self/stat", O_RDONLY);
	if (fd < 0) return 0;
	ssize_t n = read(fd, b, sizeof b - 1);
	close(fd);
	if (n <= 0) return 0;
	b[n] = 0;
	char *s = strrchr(b, ')');   /* the name may hold spaces */
	if (!s) return 0;
	unsigned long v = 0;
	for (int field = 2; field < 47 && s; field++) s = strchr(s + 1, ' ');
	if (s) v = strtoul(s + 1, NULL, 10);
	return v;
}

static int check(const char *who)
{
	uintptr_t start = entry_;
	if (kbrk(0) != start) { printf("FAIL %s break moved\n", who); return 1; }
	if (kbrk(start + 4 * PG) != start + 4 * PG) { printf("FAIL %s grow\n", who); return 1; }
	*(volatile char *)(start + PG) = 1;
	uintptr_t low[] = { 0x1000, (uintptr_t)&data_word, floor_ - PG, floor_ - 1 };
	for (unsigned i = 0; i < sizeof low / sizeof low[0]; i++) {
		uintptr_t r = kbrk(low[i]);
		if (r != start + 4 * PG) { printf("FAIL %s brk(%#lx)=%#lx want %#lx\n", who, (unsigned long)low[i], (unsigned long)r, (unsigned long)(start + 4 * PG)); return 1; }
	}
	data_word++;   /* still mapped and writable */
	if (*(volatile char *)(start + PG) != 1) { printf("FAIL %s heap lost\n", who); return 1; }
	if (kbrk(start) != start) { printf("FAIL %s shrink to the start\n", who); return 1; }
	return 0;
}

int main(void)
{
	entry_ = kbrk(0);
	floor_ = start_brk();
	if (floor_ == 0 || floor_ > entry_) { printf("FAIL start_brk %#lx, break %#lx\n", (unsigned long)floor_, (unsigned long)entry_); return 1; }
	if (check("parent")) return 1;
	pid_t c = fork();
	if (c == 0) _exit(check("child"));
	int st = 0;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { printf("FAIL child status=%x\n", st); return 1; }
	if (data_word != 0x5a5b) { printf("FAIL data word %#x\n", data_word); return 1; }
	printf("OK\n");
	return 0;
}
