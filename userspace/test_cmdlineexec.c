/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /proc/<pid>/cmdline while <pid> replaces itself by exec over and over, with
 * long and short arguments in turn: each read gives one whole argument list
 * (or nothing, in the middle of an exec), never a mix. Prints FAIL lines, then OK. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>


static void again(int k)
{
	static const int len[4] = { 3000, 40, 900, 200 };
	char num[2] = { (char)('0' + k), 0 }, arg[3001];
	memset(arg, 'a' + k, (size_t)len[k]);
	arg[len[k]] = 0;
	execl("/proc/self/exe", "cmdlineexec", num, arg, (char *)NULL);
	_exit(9);
}

int main(int argc, char **argv)
{
	static const int len[4] = { 3000, 40, 900, 200 };
	if (argc == 3) again((argv[1][0] - '0' + 1) & 3);
	pid_t p = fork();
	if (p == 0) again(0);
	char path[64], b[8192];
	snprintf(path, sizeof(path), "/proc/%d/cmdline", (int)p);
	struct timespec a, c;
	clock_gettime(CLOCK_MONOTONIC, &a);
	long reads = 0, bad = 0, seen[4] = { 0 };
	do {
		int fd = open(path, O_RDONLY);
		ssize_t n = fd < 0 ? -1 : read(fd, b, sizeof(b));
		if (fd >= 0) close(fd);
		reads++;
		if (n > 14 && !memcmp(b, "cmdlineexec", 12)) {
			int k = b[12] - '0', ok = k >= 0 && k < 4 && !b[13] && n == 14 + len[k] + 1 && !b[n - 1];
			for (ssize_t i = 14; ok && i < n - 1; i++) ok = b[i] == 'a' + k;
			if (ok) seen[k]++; else bad++;
		} else if (n > 0 && !seen[0] && !seen[1]) {
			;                       /* before its first exec: this program's own */
		} else if (n > 0) {
			bad++;
		}
		clock_gettime(CLOCK_MONOTONIC, &c);
	} while (c.tv_sec - a.tv_sec < 5);
	kill(p, SIGKILL);
	waitpid(p, NULL, 0);
	if (bad) printf("FAIL %ld of %ld reads were not one argument list\n", bad, reads);
	else if (!seen[0] || !seen[1]) printf("FAIL the lists were not seen (%ld reads)\n", reads);
	else puts("OK");
	return bad != 0;
}
