/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The kernel's event counters as Linux shows them. /proc/stat had "intr 0"
 * and "ctxt 0" written in, and /proc/interrupts named some lines
 * "unhandled" though their driver handled them, with no LOC/RES/CAL/TLB rows.
 * Checks:
 *  - /proc/stat: intr is a total and one count per interrupt number, ctxt,
 *    processes, procs_running and procs_blocked are numbers;
 *  - under load (100 children, a busy second) intr, ctxt and processes move;
 *    processes by at least the children made;
 *  - /proc/interrupts has the NMI, LOC, RES, CAL and TLB rows with a count
 *    per CPU, every line that counted something is named, the LOC row moves;
 *  - idle (a sleeping second) the local timer stays under 2000 a CPU and no
 *    task is created.
 * Prints OK. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int fail;
static void check(const char *n, int ok)
{
	if (!ok) { printf("  FAIL: %s\n", n); fail = 1; }
}

struct st { unsigned long long intr, ctxt, procs, running, blocked; int intr_fields, have; };

static void read_stat(struct st *s)
{
	memset(s, 0, sizeof *s);
	FILE *f = fopen("/proc/stat", "r");
	static char line[1 << 16];
	while (f && fgets(line, sizeof line, f)) {
		if (!strncmp(line, "intr ", 5)) {
			char *p = line + 5, *e;
			s->intr = strtoull(p, &e, 10);
			for (p = e; *p && *p != '\n'; s->intr_fields++) { strtoull(p, &e, 10); if (e == p) break; p = e; }
			s->have |= 1;
		}
		else if (sscanf(line, "ctxt %llu", &s->ctxt) == 1) s->have |= 2;
		else if (sscanf(line, "processes %llu", &s->procs) == 1) s->have |= 4;
		else if (sscanf(line, "procs_running %llu", &s->running) == 1) s->have |= 8;
		else if (sscanf(line, "procs_blocked %llu", &s->blocked) == 1) s->have |= 16;
	}
	if (f) fclose(f);
}

/* the arch rows of /proc/interrupts (summed over CPUs), and named lines */
static unsigned long long row(const char *name, int *found)
{
	FILE *f = fopen("/proc/interrupts", "r");
	static char line[8192];
	unsigned long long sum = 0;
	*found = 0;
	if (f && fgets(line, sizeof line, f)) {
		while (fgets(line, sizeof line, f)) {
			char *p = line;
			while (*p == ' ') p++;
			size_t n = strlen(name);
			if (strncmp(p, name, n) || p[n] != ':') continue;
			*found = 1;
			p += n + 1;
			char *e;
			for (;;) { unsigned long long v = strtoull(p, &e, 10); if (e == p) break; sum += v; p = e; }
		}
	}
	if (f) fclose(f);
	return sum;
}

static int unnamed_lines(void)
{
	FILE *f = fopen("/proc/interrupts", "r");
	static char line[8192];
	int bad = 0;
	if (f && fgets(line, sizeof line, f))
		while (fgets(line, sizeof line, f)) {
			char *p = line;
			while (*p == ' ') p++;
			if (*p < '0' || *p > '9') continue;          /* the arch rows */
			int counted = 0;
			char *q = strchr(p, ':'), *e;
			for (q = q ? q + 1 : p; ; q = e) { unsigned long long v = strtoull(q, &e, 10); if (e == q) break; if (v) counted = 1; }
			if (counted && strstr(line, "unhandled")) { printf("  unnamed: %s", line); bad++; }
		}
	if (f) fclose(f);
	return bad;
}

int main(void)
{
	int ncpu = (int)sysconf(_SC_NPROCESSORS_ONLN);
	struct st a, b, c;
	read_stat(&a);
	check("/proc/stat intr ctxt processes procs_running procs_blocked", a.have == 31);
	check("intr has a count per interrupt number", a.intr_fields >= 16);
	int found;
	const char *rows[] = { "NMI", "LOC", "RES", "CAL", "TLB" };
	for (int i = 0; i < 5; i++) { row(rows[i], &found); if (!found) printf("  no %s row\n", rows[i]); check("arch row", found); }
	unsigned long long loc0 = row("LOC", &found);

	for (int i = 0; i < 100; i++) { pid_t p = fork(); if (!p) _exit(0); if (p > 0) waitpid(p, NULL, 0); }
	time_t end = time(NULL) + 1;
	for (volatile unsigned long x = 0; time(NULL) <= end; x++) ;
	read_stat(&b);
	unsigned long long loc1 = row("LOC", &found);
	if (b.ctxt <= a.ctxt || b.intr <= a.intr || b.procs < a.procs + 100)
		printf("  intr %llu->%llu ctxt %llu->%llu processes %llu->%llu\n", a.intr, b.intr, a.ctxt, b.ctxt, a.procs, b.procs);
	check("intr moves under load", b.intr > a.intr);
	check("ctxt moves under load", b.ctxt >= a.ctxt + 100);
	check("processes counts the children", b.procs >= a.procs + 100);
	check("LOC moves", loc1 > loc0);
	check("every counted line is named", unnamed_lines() == 0);

	sleep(1);   /* settle */
	read_stat(&b);
	loc0 = row("LOC", &found);
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	sleep(1);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	read_stat(&c);
	loc1 = row("LOC", &found);
	double secs = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
	double loc_rate = (double)(loc1 - loc0) / secs / (ncpu > 0 ? ncpu : 1);
	printf("  idle: LOC %.0f/s a CPU, ctxt %.0f/s, intr %.0f/s, processes +%llu\n", loc_rate,
	       (double)(c.ctxt - b.ctxt) / secs, (double)(c.intr - b.intr) / secs, c.procs - b.procs);
	check("idle local timer under 2000/s a CPU", loc_rate < 2000);
	check("idle: no task created", c.procs - b.procs < 20);
	puts(fail ? "FAIL" : "OK");
	return fail;
}
