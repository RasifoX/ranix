/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * What a process's memory is for, as proc(5) has it: in /proc/PID/status VmData is
 * its private writable regions but the stack, VmStk the stack, VmExe the program's
 * text and VmLib the text of everything else; statm gives text and data plus stack
 * in pages. Each is held against the regions in /proc/PID/maps, and an address space
 * that changes changes them, touched or not (LTP in6_02 looks for a leak in VmData).
 * FAIL lines, then OK or FAIL; passes on Linux 6.1. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

enum { DATA, STACK, TEXT, LIB, KINDS };
static const char *const line[KINDS] = { "VmData:", "VmStk:", "VmExe:", "VmLib:" };
static int bad;

static void status(long kb[KINDS])
{
	char l[256];
	FILE *f = fopen("/proc/self/status", "r");
	for (int i = 0; i < KINDS; i++) kb[i] = -1;
	while (f && fgets(l, sizeof l, f))
		for (int i = 0; i < KINDS; i++)
			if (!strncmp(l, line[i], strlen(line[i]))) kb[i] = strtol(l + strlen(line[i]), NULL, 10);
	if (f) fclose(f);
}

static void maps(long kb[KINDS])
{
	char l[512], exe[256] = "", mode[8], path[256];
	unsigned long a, b;
	FILE *f = fopen("/proc/self/maps", "r");
	if (readlink("/proc/self/exe", exe, sizeof exe - 1) < 0) bad = 1;
	memset(kb, 0, KINDS * sizeof *kb);
	while (f && fgets(l, sizeof l, f)) {
		path[0] = 0;
		if (sscanf(l, "%lx-%lx %7s %*s %*s %*s %255[^\n]", &a, &b, mode, path) < 3) continue;
		long n = (long)(b - a) / 1024;
		if (!strcmp(path, "[stack]")) kb[STACK] += n;
		else if (mode[1] == 'w' && mode[3] == 'p') kb[DATA] += n;
		else if (mode[2] == 'x' && mode[1] != 'w') kb[strcmp(path, exe) ? LIB : TEXT] += n;
	}
	if (f) fclose(f);
}

static void same(const char *when)
{
	long s[KINDS], m[KINDS], pg = sysconf(_SC_PAGESIZE) / 1024, t[7] = { 0 };
	status(s);
	maps(m);
	for (int i = 0; i < KINDS; i++) {
		if (s[i] == m[i] && s[i] >= 0) continue;
		printf("FAIL %s: %s %ld kB, the regions say %ld\n", when, line[i], s[i], m[i]);
		bad = 1;
	}
	FILE *f = fopen("/proc/self/statm", "r");
	if (!f || fscanf(f, "%ld %ld %ld %ld %ld %ld %ld", t, t + 1, t + 2, t + 3, t + 4, t + 5, t + 6) != 7 ||
	    t[3] != m[TEXT] / pg || t[4] != 0 || t[5] != (m[DATA] + m[STACK]) / pg) {
		printf("FAIL %s: statm text %ld lib %ld data %ld\n", when, t[3], t[4], t[5]);
		bad = 1;
	}
	if (f) fclose(f);
}

static void grew(const char *what, int kind, long before[KINDS], long by)
{
	long s[KINDS];
	status(s);
	for (int i = 0; i < KINDS; i++) {
		long want = before[i] + (i == kind ? by : 0);
		if (s[i] == want) continue;
		printf("FAIL %s: %s from %ld to %ld kB, not %ld\n", what, line[i], before[i], s[i], want);
		bad = 1;
	}
	same(what);
}

static int deep(int n) { volatile char b[65536]; memset((char *)b, 1, sizeof b); return n ? deep(n - 1) + b[n] : b[1]; }

int main(void)
{
	enum { MB = 16 };
	size_t len = MB << 20;
	long was[KINDS];
	setvbuf(stdout, NULL, _IONBF, 0);
	free(malloc(100000));   /* stdio and the heap have what they need */
	same("at the start");
	status(was);
	char *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	grew("a private writable mapping", DATA, was, MB * 1024);
	char *q = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	grew("a shared one", DATA, was, MB * 1024);
	mprotect(p, len / 2, PROT_READ);
	grew("half of it read-only", DATA, was, MB * 512);
	mprotect(p, len / 2, PROT_READ | PROT_EXEC);
	grew("half of it code", KINDS, (long[]){ was[DATA] + MB * 512, was[STACK], was[TEXT], was[LIB] + MB * 512 }, 0);
	munmap(p, len);
	munmap(q, len);
	grew("all unmapped", DATA, was, 0);
	deep(20);
	long now[KINDS];
	status(now);
	if (now[STACK] < was[STACK] + 1024) {
		printf("FAIL VmStk %ld kB after 1.3 MB of calls, was %ld\n", now[STACK], was[STACK]);
		bad = 1;
	}
	same("a deeper stack");
	puts(bad ? "FAIL" : "OK");
	return bad;
}
