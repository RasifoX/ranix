/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /proc names processes by number and nothing else: the idle task (0) is not
 * listed and not found, nor is a pid written another way (a zero in front, one
 * that only fits after wrapping around). The same for fd/ and task/.
 * Prints OK, or FAIL with what was wrong. */
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

static int bad;

static void there(const char *path, int want)
{
	struct stat st;
	int is = lstat(path, &st) == 0;
	if (is == want) return;
	printf("FAIL %s is %sthere\n", path, is ? "" : "not ");
	bad = 1;
}

int main(void)
{
	static const char *const dirs[] = { "/proc", "/proc/self/task", "/proc/self/fd" };
	char path[96];
	int pid = getpid(), found = 0;
	DIR *d = opendir("/proc");
	for (struct dirent *e; d && (e = readdir(d)); ) {
		if (!isdigit((unsigned char)e->d_name[0])) continue;
		int n = 0;
		sscanf(e->d_name, "%d", &n);
		if (n < 1) { printf("FAIL /proc lists %s\n", e->d_name); bad = 1; }
		found |= n == pid;
	}
	if (d) closedir(d);
	if (!found) { printf("FAIL /proc does not list pid %d\n", pid); bad = 1; }
	there("/proc/0", 0);
	there("/proc/self/task/0", 0);
	there("/proc/self/fd/0", dup2(1, 0) == 0);
	for (int i = 0; i < 3; i++) {
		int n = i == 2 ? 1 : pid;
		snprintf(path, sizeof path, "%s/%d", dirs[i], n); there(path, 1);
		snprintf(path, sizeof path, "%s/0%d", dirs[i], n); there(path, 0);
		snprintf(path, sizeof path, "%s/%lld", dirs[i], (1LL << 32) + n); there(path, 0);
		snprintf(path, sizeof path, "%s/%dx", dirs[i], n); there(path, 0);
	}
	printf("%s\n", bad ? "FAIL" : "OK");
	return bad;
}
