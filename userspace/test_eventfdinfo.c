/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /proc/self/fdinfo of an eventfd: eventfd-count (hex) and eventfd-semaphore
 * follow the real counter. The semaphore line is Linux 6.6+, so its absence
 * is accepted; present, it must be right. */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/eventfd.h>

/* 0 when fdinfo has eventfd-count; *sem is 0/1, or -1 if absent */
static int info(int fd, long long *cnt, int *sem)
{
	char path[64], buf[1024];
	snprintf(path, sizeof path, "/proc/self/fdinfo/%d", fd);
	int f = open(path, O_RDONLY);
	if (f < 0) return -1;
	ssize_t n = read(f, buf, sizeof buf - 1);
	close(f);
	if (n <= 0) return -1;
	buf[n] = 0;
	*cnt = -1; *sem = -1;
	char *p = strstr(buf, "eventfd-count:");
	if (p) *cnt = (long long)strtoull(p + 14, NULL, 16);
	p = strstr(buf, "eventfd-semaphore:");
	if (p) *sem = atoi(p + 18);
	return *cnt >= 0 ? 0 : -1;
}

int main(void)
{
	long long cnt; int sem;
	int fd = eventfd(0, EFD_SEMAPHORE);
	if (fd < 0) { puts("FAIL create"); return 1; }
	uint64_t v = 3;
	if (write(fd, &v, 8) != 8) { puts("FAIL write"); return 1; }

	if (info(fd, &cnt, &sem) < 0) { puts("FAIL fdinfo"); return 1; }
	if (cnt != 3) { printf("FAIL count %lld != 3\n", cnt); return 1; }
	if (sem != -1 && sem != 1) { printf("FAIL semaphore %d != 1\n", sem); return 1; }

	if (read(fd, &v, 8) != 8 || v != 1) { puts("FAIL read"); return 1; }
	if (info(fd, &cnt, &sem) < 0) { puts("FAIL fdinfo2"); return 1; }
	if (cnt != 2) { printf("FAIL count %lld != 2\n", cnt); return 1; }

	int pf = eventfd(0, 0);
	if (pf < 0) { puts("FAIL create plain"); return 1; }
	if (info(pf, &cnt, &sem) < 0) { puts("FAIL fdinfo plain"); return 1; }
	if (sem != -1 && sem != 0) { printf("FAIL plain semaphore %d != 0\n", sem); return 1; }

	puts("OK");
	return 0;
}
