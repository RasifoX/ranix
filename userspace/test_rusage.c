/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* getrusage fills the counters, not only the times: page faults, peak RSS,
 * voluntary context switches, for the process and for its reaped children.
 * They were all 0 (only ru_utime/ru_stime were filled), so /usr/bin/time -v,
 * build tools' memory reports and Python's resource module read nothing.
 * Prints OK. */
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#define MB (1L << 20)

static void touch(long bytes)
{
	char *m = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	for (long o = 0; o < bytes; o += 4096) m[o] = 1;
	munmap(m, bytes);
}

int main(void)
{
	struct rusage a, b;
	getrusage(RUSAGE_SELF, &a);
	touch(32 * MB);                                  /* 8192 page faults, 32 MB resident */
	for (int i = 0; i < 10; i++) usleep(1000);       /* 10 sleeps: voluntary switches */
	getrusage(RUSAGE_SELF, &b);
	if (b.ru_minflt - a.ru_minflt < 8000) { printf("FAIL minflt +%ld for 8192 faults\n", b.ru_minflt - a.ru_minflt); return 1; }
	if (b.ru_maxrss < 32 * 1024) { printf("FAIL maxrss %ld KB after 32 MB\n", b.ru_maxrss); return 1; }
	if (b.ru_nvcsw - a.ru_nvcsw < 10) { printf("FAIL nvcsw +%ld for 10 sleeps\n", b.ru_nvcsw - a.ru_nvcsw); return 1; }

	pid_t c = fork();
	if (c == 0) { touch(48 * MB); _exit(0); }
	waitpid(c, NULL, 0);
	struct rusage ch;
	getrusage(RUSAGE_CHILDREN, &ch);
	if (ch.ru_minflt < 12000) { printf("FAIL children minflt %ld for 12288 faults\n", ch.ru_minflt); return 1; }
	if (ch.ru_maxrss < 48 * 1024) { printf("FAIL children maxrss %ld KB after 48 MB\n", ch.ru_maxrss); return 1; }
	puts("OK");
	return 0;
}
