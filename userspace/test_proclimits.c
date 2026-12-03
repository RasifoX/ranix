// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* /proc/PID/limits as Linux: the header, sixteen rows in its column layout,
 * values agreeing with getrlimit (after a setrlimit, and for another process
 * read by pid), "unlimited" for RLIM_INFINITY. Ranix had no such file. OK. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static const char *names[] = { "Max cpu time", "Max file size", "Max data size", "Max stack size",
	"Max core file size", "Max resident set", "Max processes", "Max open files", "Max locked memory",
	"Max address space", "Max file locks", "Max pending signals", "Max msgqueue size",
	"Max nice priority", "Max realtime priority", "Max realtime timeout" };

/* the soft and hard values of a row, as text */
static int row(const char *path, const char *name, char *soft, char *hard, int *rows)
{
	FILE *f = fopen(path, "r");
	if (!f) return -1;
	char l[256];
	int found = 0, n = 0;
	if (!fgets(l, sizeof l, f) || strncmp(l, "Limit                     Soft Limit           Hard Limit           Units", 72)) { fclose(f); return -2; }
	while (fgets(l, sizeof l, f)) {
		n++;
		if (strlen(l) < 68) continue;
		if (!strncmp(l, name, strlen(name)) && l[strlen(name)] == ' ') {
			if (sscanf(l + 26, "%31s", soft) != 1 || sscanf(l + 47, "%31s", hard) != 1) { fclose(f); return -3; }
			found = 1;
		}
	}
	fclose(f);
	if (rows) *rows = n;
	return found ? 0 : -4;
}

static void fmt(rlim_t v, char *o) { if (v == RLIM_INFINITY) strcpy(o, "unlimited"); else sprintf(o, "%llu", (unsigned long long)v); }

int main(void)
{
	char s[32], h[32], es[32], eh[32];
	int rows = 0;
	for (unsigned i = 0; i < sizeof names / sizeof *names; i++) {
		int r = row("/proc/self/limits", names[i], s, h, i ? NULL : &rows);
		if (r == -1) FAIL("no /proc/self/limits");
		if (r == -2) FAIL("/proc/self/limits header is not Linux's");
		if (r) FAIL("row \"%s\" missing or malformed (%d)", names[i], r);
	}
	if (rows != 16) FAIL("%d rows, Linux has 16", rows);
	struct rlimit rl = { 777, 4000 };
	if (setrlimit(RLIMIT_NOFILE, &rl)) FAIL("setrlimit");
	rl.rlim_cur = 12345; rl.rlim_max = RLIM_INFINITY;
	getrlimit(RLIMIT_CORE, &rl);
	rl.rlim_cur = 12345;
	if (setrlimit(RLIMIT_CORE, &rl)) FAIL("setrlimit core");
	struct { int res; const char *name; } chk[] = { { RLIMIT_NOFILE, "Max open files" }, { RLIMIT_CORE, "Max core file size" },
		{ RLIMIT_STACK, "Max stack size" }, { RLIMIT_AS, "Max address space" } };
	for (unsigned i = 0; i < 4; i++) {
		getrlimit(chk[i].res, &rl); fmt(rl.rlim_cur, es); fmt(rl.rlim_max, eh);
		if (row("/proc/self/limits", chk[i].name, s, h, NULL)) FAIL("reading %s", chk[i].name);
		if (strcmp(s, es) || strcmp(h, eh)) FAIL("%s: file says %s / %s, getrlimit %s / %s", chk[i].name, s, h, es, eh);
	}
	int pf[2];
	if (pipe(pf)) FAIL("pipe");
	pid_t c = fork();
	if (c == 0) { struct rlimit x = { 333, 3000 }; setrlimit(RLIMIT_NOFILE, &x); char z; close(pf[1]); if (read(pf[0], &z, 1) < 0) _exit(1); _exit(0); }
	usleep(200000);
	char path[64];
	snprintf(path, sizeof path, "/proc/%d/limits", c);
	int r = row(path, "Max open files", s, h, NULL);
	close(pf[1]); waitpid(c, NULL, 0);
	if (r) FAIL("reading %s (%d)", path, r);
	if (strcmp(s, "333") || strcmp(h, "3000")) FAIL("the child's open files read %s / %s by pid, it set 333 / 3000", s, h);
	puts("OK");
	return 0;
}
