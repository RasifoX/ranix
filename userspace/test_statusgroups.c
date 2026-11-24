// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* /proc/PID/status "Groups:" as Linux prints it: every group followed by a
 * space ("Groups:\t5 7 \n"), none: "Groups:\t\n". Chromium's crashpad parses
 * it strictly ("format error: unrecognized Groups format"). Root only. OK. */
#define _GNU_SOURCE
#include <grp.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int groups_line(char *out, size_t n)
{
	FILE *f = fopen("/proc/self/status", "r"); char l[512]; int ok = 0;
	while (f && fgets(l, sizeof l, f)) if (!strncmp(l, "Groups:", 7)) { snprintf(out, n, "%s", l); ok = 1; }
	if (f) fclose(f);
	return ok;
}

static int check(const gid_t *g, int n, const char *want)
{
	pid_t c = fork();
	if (c == 0) {
		char l[512];
		if (setgroups((size_t)n, g) || !groups_line(l, sizeof l)) _exit(2);
		if (strcmp(l, want)) { printf("FAIL got \"%.*s\" want \"%.*s\"\n", (int)strlen(l) - 1, l, (int)strlen(want) - 1, want); _exit(1); }
		_exit(0);
	}
	int st; waitpid(c, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : 3;
}

int main(void)
{
	gid_t two[] = { 5, 7 };
	if (check(two, 2, "Groups:\t5 7 \n")) return 1;
	if (check(NULL, 0, "Groups:\t\n")) return 1;
	puts("OK");
	return 0;
}
