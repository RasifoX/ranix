/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The console's serial port works by interrupts, also when nobody ever typed there:
 * /proc/interrupts has it, with a count. A port that is not known to interrupt has to
 * be read by the clock instead, and in a guest each of those reads leaves the guest. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>

static int has(const char *file, const char *a, const char *b, char *line, size_t n)
{
	FILE *f = fopen(file, "r");
	int r = 0;
	while (f && !r && fgets(line, (int)n, f)) r = strstr(line, a) || strstr(line, b);
	if (f) fclose(f);
	return r;
}

int main(void)
{
	char line[4096];
	if (!has("/proc/ioports", "serial", "serial", line, sizeof(line))) { fprintf(stderr, "no serial port: skipped\n"); puts("OK"); return 0; }
	fprintf(stderr, "a line for the transmitter to send\n");
	usleep(200000);
	/* every line that names a serial port: with two, one may stand idle */
	FILE *f = fopen("/proc/interrupts", "r");
	unsigned long long sum = 0;
	int lines = 0;
	while (f && fgets(line, sizeof(line), f)) {
		if (!strstr(line, "serial") && !strstr(line, "ttyS")) continue;
		lines++;
		fprintf(stderr, "%s", line);
		char *p = strchr(line, ':');
		for (p = p ? p + 1 : line; ; ) {
			char *e;
			unsigned long long v = strtoull(p, &e, 10);
			if (e == p || (*e != ' ' && *e != '\t')) break;
			sum += v;
			p = e;
		}
	}
	if (f) fclose(f);
	if (!lines) { puts("FAIL no interrupt of the serial port"); return 1; }
	if (!sum) { puts("FAIL no serial port has interrupted"); return 1; }
	puts("OK");
	return 0;
}
