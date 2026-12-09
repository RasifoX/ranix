/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /proc/PID/stack, as Linux's: where a task stopped in the kernel, one return
 * address a line as "[<0>] name+off/size". A child asleep in nanosleep shows
 * the sleep in its stack to root; a user without CAP_SYS_ADMIN cannot open it
 * (kernel addresses). Prints FAIL lines, then OK or FAIL. Run as root. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void)
{
	int fails = 0;
	pid_t c = fork();
	if (c == 0) { sleep(30); _exit(0); }
	usleep(300000);
	char path[64], buf[4096] = {0};
	snprintf(path, sizeof path, "/proc/%d/stack", (int)c);
	int fd = open(path, O_RDONLY);
	ssize_t n = fd >= 0 ? read(fd, buf, sizeof buf - 1) : -1;
	if (fd >= 0) close(fd);
	if (n <= 0) { printf("FAIL reading %s: %s\n", path, n < 0 ? strerror(errno) : "empty"); fails++; }
	else if (!strstr(buf, "[<0>] ") || !strstr(buf, "nanosleep")) { printf("FAIL a sleeping child's stack does not show the sleep: %.200s\n", buf); fails++; }
	pid_t u = fork();
	if (u == 0) {
		if (setgid(65534) || setuid(65534)) _exit(2);
		int f2 = open(path, O_RDONLY);
		_exit(f2 < 0 && (errno == EACCES || errno == EPERM) ? 0 : 1);
	}
	int st = 0;
	waitpid(u, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { printf("FAIL a user without CAP_SYS_ADMIN could open %s\n", path); fails++; }
	kill(c, SIGKILL);
	waitpid(c, NULL, 0);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
