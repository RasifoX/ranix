/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A /proc/PID lookup builds an uncached inode for the walk. Every syscall that
 * walked there and did not open the file used to leave that inode behind:
 * symlink, readlink, unlink, rename, stat, access and two walks in one call. A
 * fuzzer left thousands. Here each of those runs 2000 times, failing as it
 * must, and the kernel's live kmalloc count (/proc/vmstat kmalloc_live) has to
 * come back to where it was. Opens and closes run alongside: the inode an open
 * keeps must outlive the syscall, and one freed by a failed open must not be
 * freed twice. Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static long live(void)
{
	FILE *f = fopen("/proc/vmstat", "r");
	char line[160];
	long r = -1;
	if (!f) return -1;
	while (fgets(line, sizeof line, f))
		if (!strncmp(line, "kmalloc_live ", 13)) r = atol(line + 13);
	fclose(f);
	return r;
}

static void round_once(void)
{
	char b[256];
	struct stat st;
	(void)!symlink("x", "/proc/self/status");            /* EEXIST */
	(void)!readlink("/proc/self/status", b, sizeof b);  /* EINVAL: not a link */
	(void)!unlink("/proc/self/status");                 /* EACCES/EPERM */
	(void)!rename("/proc/self/status", "/proc/self/x"); /* two walks, both volatile */
	(void)!stat("/proc/self/status/x", &st);            /* ENOTDIR past a /proc file */
	(void)!access("/proc/self/fd/0", R_OK);
	(void)!stat("/proc/self/mem", &st);
	(void)!mkdir("/proc/self/fd/new", 0700);            /* ENOENT/EACCES */
	int fd = open("/proc/self/status", O_RDONLY);       /* kept past the syscall */
	if (fd >= 0) {
		(void)!read(fd, b, sizeof b);
		(void)!fstatat(fd, "", &st, AT_EMPTY_PATH);
		close(fd);
	}
	fd = open("/proc/self/status", O_WRONLY | O_TRUNC);   /* refused (or, as root, allowed): either way its own */
	if (fd >= 0) close(fd);
}

int main(void)
{
	int fails = 0;
	for (int i = 0; i < 50; i++) round_once();           /* caches, slab pages */
	long before = live();
	for (int i = 0; i < 2000; i++) round_once();
	long after = live();
	if (before < 0 || after < 0) { printf("FAIL no kmalloc_live in /proc/vmstat\n"); return 1; }
	/* 2000 rounds of 10 walks each leaked 20000+ blocks; allow scheduling noise */
	if (after - before > 300) {
		printf("FAIL kmalloc_live %ld -> %ld (+%ld) after 2000 rounds of failing /proc calls\n",
		       before, after, after - before);
		fails++;
	}
	if (chdir("/proc/self") == 0) { (void)!chdir("/"); }   /* a cwd under /proc: refused or held, never freed early */
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
