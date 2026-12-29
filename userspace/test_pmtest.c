/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /sys/power/pm_test, as on Linux: a sleep taken up to one step and back by itself
 * after five seconds: "devices" (their drivers have stopped them), "processors" (all but
 * one are parked), "core" (the whole sleep). It tells at which step a machine that never
 * wakes up stays. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static double now(void) { struct timespec t; clock_gettime(CLOCK_BOOTTIME, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static int put(const char *p, const char *s)
{
	int fd = open(p, O_WRONLY), r;
	if (fd < 0) return -errno;
	r = write(fd, s, strlen(s)) == (ssize_t)strlen(s) ? 0 : -errno;
	close(fd);
	return r;
}

int main(void)
{
	static const char *const step[] = { "devices\n", "processors\n", "core\n" };
	int bad = 0, r;
	char b[128] = "";
	if ((r = put("/sys/power/pm_test", "none\n")) == -ENOENT || access("/sys/power/state", W_OK)) { puts("no sleep here: skipped"); puts("OK"); return 0; }
	if (r) { printf("FAIL pm_test: %s\n", strerror(-r)); return 1; }
	if (put("/sys/power/pm_test", "nothing\n") != -EINVAL) { puts("FAIL an unknown step is taken"); bad++; }
	for (int i = 0; i < 3; i++) {
		double t = now();
		if ((r = put("/sys/power/pm_test", step[i])) || (r = put("/sys/power/state", "freeze\n"))) { printf("FAIL %.*s: %s\n", (int)strlen(step[i]) - 1, step[i], strerror(-r)); bad++; continue; }
		t = now() - t;
		printf("%.*s: back after %.2f s\n", (int)strlen(step[i]) - 1, step[i], t);
		if (t < 4.5 || t > 7.5) { puts("FAIL not five seconds"); bad++; }
	}
	int fd = open("/sys/power/pm_test", O_RDONLY);
	if (fd < 0 || read(fd, b, sizeof b - 1) < 1 || strcmp(b, "none [core] processors devices\n")) { printf("FAIL pm_test reads '%s'\n", b); bad++; }
	if (fd >= 0) close(fd);
	put("/sys/power/pm_test", "none\n");
	if (!bad) puts("OK");
	return bad != 0;
}
