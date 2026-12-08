/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* W^X for a program as exec maps it, and /proc/self/maps as Linux writes it.
 * Each loaded segment keeps its own permissions: code is readable and
 * executable, never writable; data is writable, never executable; read-only
 * data is neither. Exec registered the whole image as one rwx area, so a write
 * to the program's own code was let through. Checked here:
 * - a write to this program's code (main) and to its read-only data faults;
 * - no line of /proc/self/maps is both writable and executable;
 * - the program's own lines name its file (the path, a device and an inode),
 *   and the dynamic loader's, when there is one, name the loader (LTP
 *   landlock04 adds a rule for every ".so" it finds there).
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static sigjmp_buf jb;
static void on_segv(int s) { (void)s; siglongjmp(jb, 1); }
static const char rodata[64] = "read-only data";
static int fails;

static int write_faults(volatile char *p)
{
	struct sigaction sa = { .sa_handler = on_segv }, old;
	sigaction(SIGSEGV, &sa, &old);
	sigaction(SIGBUS, &sa, NULL);
	int faulted = 0;
	if (sigsetjmp(jb, 1) == 0) {
		char c = *p;
		*p = c;   /* the same byte back: if it is allowed, nothing changes */
	} else {
		faulted = 1;
	}
	sigaction(SIGSEGV, &old, NULL);
	return faulted;
}

int main(int argc, char **argv)
{
	(void)argc;
	if (!write_faults((volatile char *)(void *)main)) { printf("FAIL a write to the program's code went through\n"); fails++; }
	if (!write_faults((volatile char *)rodata)) { printf("FAIL a write to read-only data went through\n"); fails++; }

	char self[512] = "";
	ssize_t sl = readlink("/proc/self/exe", self, sizeof self - 1);
	if (sl > 0) self[sl] = '\0';
	FILE *f = fopen("/proc/self/maps", "r");
	if (!f) { printf("FAIL no /proc/self/maps\n"); return 1; }
	char line[1024];
	int own = 0, loader = 0, wx = 0;
	while (fgets(line, sizeof line, f)) {
		char perms[8] = "", path[512] = "";
		unsigned long ino = 0;
		if (sscanf(line, "%*x-%*x %7s %*x %*s %lu %511s", perms, &ino, path) < 2) continue;
		if (perms[1] == 'w' && perms[2] == 'x') { wx++; printf("FAIL writable and executable: %s", line); }
		if (sl > 0 && !strcmp(path, self) && ino) own++;
		if (strstr(path, "ld-musl") || strstr(path, "ld-linux")) loader++;
	}
	fclose(f);
	if (sl > 0 && !own) { printf("FAIL no maps line names the program (%s)\n", self); fails++; }
	if (argv[1] && !strcmp(argv[1], "dynamic") && !loader) { printf("FAIL no maps line names the dynamic loader\n"); fails++; }
	fails += wx;
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
