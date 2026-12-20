/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Text a user chose that reaches the kernel log (here a task name in the
 * fault report) cannot end the line and start a record of its own: control
 * bytes come out as \xNN, as Linux writes them in /dev/kmsg. The name holds a
 * newline, a carriage return and an escape; no record may start with the
 * text after them, and the report shows the escaped form. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/prctl.h>
#include <sys/wait.h>

#define NOBODY 65534

int main(void)
{
	pid_t c = fork();
	if (c == 0) {
		if (setgid(NOBODY) || setuid(NOBODY)) _exit(3);
		prctl(PR_SET_NAME, "k\nKLOGNAME1\r\033Z", 0, 0, 0);
		*(volatile int *)0 = 0;
		_exit(0);
	}
	int st = 0;
	waitpid(c, &st, 0);
	if (!WIFSIGNALED(st)) { printf("FAIL child status=%x\n", st); return 1; }
	int fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
	if (fd < 0) { printf("FAIL open /dev/kmsg errno=%d\n", errno); return 1; }
	char b[2048];
	ssize_t n;
	int own = 0, escaped = 0;
	while ((n = read(fd, b, sizeof b - 1)) > 0 || (n < 0 && errno == EPIPE)) {
		if (n <= 0) continue;
		b[n] = 0;
		char *m = strchr(b, ';');
		if (!m) continue;
		if (!strncmp(m + 1, "KLOGNAME1", 9)) own++;
		if (strstr(m + 1, "k\\x0aKLOGNAME1\\x0d\\x1bZ")) escaped++;
	}
	close(fd);
	if (own) { printf("FAIL %d record(s) start with the name's text\n", own); return 1; }
	if (!escaped) { printf("FAIL no fault report with the escaped name\n"); return 1; }
	printf("OK\n");
	return 0;
}
