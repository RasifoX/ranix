// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* kernel.pid_max as Linux's: root may set it from 301 to PID_MAX_LIMIT
 * (4194304 on 64-bit, 32768 on 32-bit; EINVAL outside), and new pids stay
 * below it, coming from 300 up once they wrap (RESERVED_PIDS). Ranix's was a
 * constant that refused writes (LTP fork13). Root; puts the value back. Not run
 * on a live Linux host: it lowers a system-wide limit. OK. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define F "/proc/sys/kernel/pid_max"
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); restore(); return 1; } while (0)

static char saved[32];

static int put(const char *v)
{
	int fd = open(F, O_WRONLY);
	if (fd < 0) return -errno;
	int r = write(fd, v, strlen(v)) < 0 ? -errno : 0;
	close(fd);
	return r;
}

static long get(void)
{
	char b[32] = {0};
	int fd = open(F, O_RDONLY);
	if (fd < 0) return -1;
	if (read(fd, b, sizeof b - 1) < 0) b[0] = 0;
	close(fd);
	return strtol(b, NULL, 10);
}

static void restore(void) { if (saved[0]) put(saved); }

int main(void)
{
	long old = get();
	if (old <= 0) { puts("FAIL reading " F); return 1; }
	snprintf(saved, sizeof saved, "%ld", old);
	char top[32];
	snprintf(top, sizeof top, "%ld", sizeof(long) == 8 ? 4194305L : 32769L);
	if (put("300") != -EINVAL) FAIL("pid_max 300 accepted (Linux's least is 301)");
	if (put(top) != -EINVAL) FAIL("pid_max %s accepted (past PID_MAX_LIMIT)", top);
	int e;
	if ((e = put(sizeof(long) == 8 ? "4194304" : "32768"))) FAIL("pid_max at PID_MAX_LIMIT refused: %s", strerror(-e));
	if ((e = put("400"))) FAIL("pid_max 400 refused: %s", strerror(-e));
	if (get() != 400) FAIL("pid_max reads %ld after writing 400", get());
	for (int k = 0; k < 20; k++) {
		pid_t c = fork();
		if (c == 0) _exit(0);
		if (c < 0) FAIL("fork %d under pid_max 400: %s", k, strerror(errno));
		waitpid(c, NULL, 0);
		/* 300 to 399 once wrapped; a young system may not have wrapped yet */
		if (c >= 400) FAIL("pid %d under pid_max 400", (int)c);
	}
	restore();
	if (get() != old) { printf("FAIL pid_max not restored to %ld\n", old); return 1; }
	puts("OK");
	return 0;
}
