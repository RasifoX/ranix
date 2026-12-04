/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* core dump: a process killed by SIGSEGV leaves an ELF ET_CORE file. We verify
 * the structure (ELF magic, e_type==ET_CORE, a PT_NOTE + PT_LOAD program
 * headers) and that real memory was dumped — a sentinel written into an mmap'd
 * page is found in the core where its PT_LOAD says that address lies (the page
 * also holds its own address): the notes' size was once miscounted and every
 * PT_LOAD pointed 8 bytes off. The core is in the process's own ELF class and
 * byte order. */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/wait.h>

#define SENTINEL_A "RANIX-CORE-SEN"
#define SENTINEL_B "TINEL-7f3a"
#define ET_CORE 4

int main(void)
{
	unlink("/tmp/core");

	pid_t pid = fork();
	if (pid == 0) {
		if (chdir("/tmp") != 0) _exit(40);
		char *pg = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
		                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (pg == MAP_FAILED) _exit(41);
		/* in two pieces: the whole literal also sits in the binary's first
		 * page, which the core holds (an ELF header page) and which comes
		 * first in address order, as on Linux */
		memcpy(pg, SENTINEL_A, sizeof(SENTINEL_A) - 1);
		memcpy(pg + sizeof(SENTINEL_A) - 1, SENTINEL_B, sizeof(SENTINEL_B));
		memcpy(pg + 64, &pg, sizeof pg);   /* where the sentinel lives */
		*(volatile int *)0 = 1;   /* SIGSEGV */
		_exit(42);
	}

	int st;
	waitpid(pid, &st, 0);
	if (!WIFSIGNALED(st) || WTERMSIG(st) != 11) {
		printf("coredump-fail signal st=%d\n", st); return 0;
	}

	int fd = open("/tmp/core", O_RDONLY);
	if (fd < 0) { printf("coredump-fail nocore\n"); return 0; }

	/* The headers from the start, the marker found by reading the whole core
	 * a piece at a time: in address order the test's own data (its bss, all
	 * zeros) comes before the mapping, so the first 2 MB were not enough. */
	static char buf[64 * 1024];
	long total = pread(fd, buf, sizeof buf, 0);
	if (total < 64 || memcmp(buf, "\177ELF", 4) != 0) { printf("coredump-fail magic\n"); return 0; }
	/* the process's own class and byte order (ELFCLASS32 MSB on mips o32) */
	int c64 = buf[4] == 2, want64 = sizeof(void *) == 8;
	int msb = buf[5] == 2, want_msb = __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__;
	if (c64 != want64 || msb != want_msb) { printf("coredump-fail class=%d data=%d\n", buf[4], buf[5]); return 0; }
	unsigned short e_type = *(unsigned short *)(buf + 16);
	unsigned short e_phnum = *(unsigned short *)(buf + (c64 ? 56 : 44));
	if (e_type != ET_CORE) { printf("coredump-fail type=%d\n", e_type); return 0; }
	if (e_phnum < 2) { printf("coredump-fail phnum=%d\n", e_phnum); return 0; }
	unsigned long phoff = c64 ? *(unsigned long *)(buf + 32) : *(unsigned int *)(buf + 28);
	if (phoff + (unsigned long)e_phnum * (c64 ? 56 : 32) > (unsigned long)total) { printf("coredump-fail headers past 64 KB\n"); return 0; }
	int saw_note = 0, saw_load = 0;
	for (int i = 0; i < e_phnum; i++) {
		unsigned int *ph = (unsigned int *)(buf + phoff + (long)i * (c64 ? 56 : 32));
		if (ph[0] == 4) saw_note = 1;
		if (ph[0] == 1) saw_load = 1;
	}
	if (!saw_note || !saw_load) { printf("coredump-fail ph note=%d load=%d\n", saw_note, saw_load); return 0; }

	/* the mmap'd sentinel must appear in the dumped memory */
	char want_s[32];   /* the marker, put together here too: never whole in the binary */
	size_t ws = sizeof(SENTINEL_A) - 1 + sizeof(SENTINEL_B);
	memcpy(want_s, SENTINEL_A, sizeof(SENTINEL_A) - 1);
	memcpy(want_s + sizeof(SENTINEL_A) - 1, SENTINEL_B, sizeof(SENTINEL_B));
	static char win[64 * 1024 + 64];
	long at = -1, base = 0;
	for (;;) {
		long n = pread(fd, win, sizeof win, base);
		if (n < (long)ws) break;
		for (long i = 0; i + (long)ws <= n; i++)
			if (win[i] == 'R' && memcmp(win + i, want_s, ws) == 0) { at = base + i; break; }
		if (at >= 0) break;
		base += n - (long)ws;   /* overlap: a marker across two pieces is still seen */
	}
	if (at < 0) { printf("coredump-fail sentinel not in the core\n"); return 0; }

	/* and at the file offset its PT_LOAD gives for its address */
	unsigned long addr = 0;
	if (pread(fd, &addr, sizeof(void *), at + 64) != (ssize_t)sizeof(void *)) { printf("coredump-fail short\n"); return 0; }
	close(fd);
	long want = -1;
	for (int i = 0; i < e_phnum; i++) {
		const char *ph = buf + phoff + (long)i * (c64 ? 56 : 32);
		unsigned long type = *(const unsigned int *)ph, off, va, fsz;
		if (c64) { off = *(const unsigned long *)(ph + 8); va = *(const unsigned long *)(ph + 16); fsz = *(const unsigned long *)(ph + 32); }
		else { off = *(const unsigned int *)(ph + 4); va = *(const unsigned int *)(ph + 8); fsz = *(const unsigned int *)(ph + 16); }
		if (type == 1 && addr >= va && addr < va + fsz) want = (long)(off + (addr - va));
	}
	if (want != at) { printf("coredump-fail sentinel at %ld, its PT_LOAD says %ld\n", at, want); return 0; }

	printf("OK\n");
	return 0;
}
