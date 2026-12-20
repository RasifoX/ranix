/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Page tables as Linux reports them. /proc/PID/status VmPTE is the tables a
 * process holds below its top level; /proc/meminfo PageTables and /proc/vmstat
 * nr_page_table_pages are those of every user process, so a child that maps
 * one page in each of N 2 MB slots grows its VmPTE and PageTables by about N
 * leaf tables, and its exit gives them back. The kernel's own tables and the
 * top levels are not in either (Linux: pte_alloc_kernel and pgd_alloc are not
 * counted in NR_PAGETABLE). Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define SLOTS 256                 /* 2 MB slots touched: 256 leaf tables, 1 MB */
#define SPAN  (2UL << 20)

static int fails;
#define FAIL(...) do { printf("FAIL "); printf(__VA_ARGS__); printf("\n"); fails++; } while (0)

/* "Key:   123 kB" from a file, in kB; -1 if absent */
static long field_kb(const char *path, const char *key)
{
	FILE *f = fopen(path, "r");
	if (!f) return -1;
	char line[256];
	size_t kl = strlen(key);
	long v = -1;
	while (fgets(line, sizeof line, f))
		if (!strncmp(line, key, kl) && line[kl] == ':') { v = strtol(line + kl + 1, NULL, 10); break; }
	fclose(f);
	return v;
}

/* "name value" from /proc/vmstat; -1 if absent */
static long vmstat(const char *key)
{
	FILE *f = fopen("/proc/vmstat", "r");
	if (!f) return -1;
	char name[128];
	long v, r = -1;
	while (fscanf(f, "%127s %ld", name, &v) == 2)
		if (!strcmp(name, key)) { r = v; break; }
	fclose(f);
	return r;
}

static long child_pte(pid_t pid)
{
	char p[64];
	snprintf(p, sizeof p, "/proc/%d/status", (int)pid);
	return field_kb(p, "VmPTE");
}

static long abs_l(long v) { return v < 0 ? -v : v; }

int main(void)
{
	long self = field_kb("/proc/self/status", "VmPTE");
	long pt0 = field_kb("/proc/meminfo", "PageTables");
	if (self <= 0) FAIL("VmPTE of this process %ld kB, want > 0", self);
	if (pt0 < self) FAIL("PageTables %ld kB below this process's VmPTE %ld kB", pt0, self);
	long nr = vmstat("nr_page_table_pages");
	long pt1 = field_kb("/proc/meminfo", "PageTables");
	if (nr < 0) FAIL("no nr_page_table_pages in /proc/vmstat");
	else if (abs_l(nr * (getpagesize() / 1024) - pt1) > 256)
		FAIL("nr_page_table_pages %ld pages, PageTables %ld kB", nr, pt1);

	int go[2], ready[2];
	if (pipe(go) || pipe(ready)) { perror("pipe"); return 1; }
	pid_t pid = fork();
	if (pid == 0) {
		char c = 0;
		close(go[1]); close(ready[0]);
		/* 2 MB aligned, one page touched per slot */
		char *m = mmap(NULL, (SLOTS + 1) * SPAN, PROT_READ | PROT_WRITE,
		               MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (m == MAP_FAILED) _exit(2);
		char *a = (char *)(((unsigned long)m + SPAN - 1) & ~(SPAN - 1));
		for (int i = 0; i < SLOTS; i++) a[(unsigned long)i * SPAN] = 1;
		if (write(ready[1], &c, 1) != 1) _exit(3);
		if (read(go[0], &c, 1) < 0) _exit(4);
		_exit(0);
	}
	close(go[0]); close(ready[1]);
	long before = field_kb("/proc/meminfo", "PageTables");
	char c;
	if (read(ready[0], &c, 1) != 1) { FAIL("child did not map"); kill(pid, SIGKILL); }
	long grown = field_kb("/proc/meminfo", "PageTables");
	long cpte = child_pte(pid);
	long want = SLOTS * 4L;   /* leaf tables, kB */
	if (cpte < want) FAIL("child VmPTE %ld kB, want at least %ld (%d leaf tables)", cpte, want, SLOTS);
	if (grown - before < want - 256)
		FAIL("PageTables grew %ld kB with the child's %d leaf tables, want about %ld", grown - before, SLOTS, want);
	if (grown - before > cpte + 512)
		FAIL("PageTables grew %ld kB, more than the child's whole VmPTE %ld kB", grown - before, cpte);
	if (write(go[1], &c, 1) != 1) FAIL("release write");
	int st;
	waitpid(pid, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) FAIL("child status 0x%x", st);
	long after = field_kb("/proc/meminfo", "PageTables");
	if (after > before + 256) FAIL("PageTables %ld kB after the child's exit, %ld before it", after, before);
	printf("VmPTE self %ld kB, child %ld kB, PageTables %ld -> %ld -> %ld kB\n", self, cpte, before, grown, after);
	puts(fails ? "FAIL" : "OK");
	return fails ? 1 : 0;
}
