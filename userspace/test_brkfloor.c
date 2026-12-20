/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The break cannot go below where the heap starts: brk to a lower address
 * (the program's data, its code, page zero) is refused and returns the
 * current break, and the program's own data stays mapped (Linux: brk below
 * mm->start_brk). Down to the start itself is allowed, in a fork and after a
 * fork too. */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#define PG 4096UL
static uintptr_t kbrk(uintptr_t a) { return (uintptr_t)syscall(SYS_brk, a); }
static volatile int data_word = 0x5a5a;   /* in .data, below the heap */
static uintptr_t floor_;                  /* the break at entry, before any allocation */

static int check(const char *who)
{
	uintptr_t start = floor_;
	if (kbrk(0) != start) { printf("FAIL %s break moved\n", who); return 1; }
	if (kbrk(start + 4 * PG) != start + 4 * PG) { printf("FAIL %s grow\n", who); return 1; }
	*(volatile char *)(start + PG) = 1;
	uintptr_t low[] = { 0x1000, (uintptr_t)&data_word, start - PG, start - 1 };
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
	floor_ = kbrk(0);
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
