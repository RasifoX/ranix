/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * /proc/ioports and /proc/iomem as Linux prints them: "start-end : name"
 * lines, two spaces per nesting level, ports at least 4 hex digits and
 * memory at least 8; iomem has System RAM; on a PC ioports has a top-level
 * "PCI ..." range (Xorg's hwEnableIO opens those) and the "keyboard" port
 * 0060; every I/O and memory region in /sys/bus/pci/devices/<addr>/resource
 * appears under its address name; a user (uid 1000) sees the same lines
 * with every address 0. Xorg crashed (signal 11) when /proc/ioports was
 * missing: it read the NULL FILE. Measured the same on Linux 5.15.
 * FAIL lines, then OK or FAIL. Root. */
#define _GNU_SOURCE
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int bad;
#define FAIL(...) do { printf("FAIL "); printf(__VA_ARGS__); printf("\n"); bad = 1; } while (0)

static char *slurp(const char *p)
{
	FILE *f = fopen(p, "r");
	if (!f) return NULL;
	static char buf[2][65536];
	static int which;
	char *b = buf[which++ & 1];
	size_t n = fread(b, 1, sizeof buf[0] - 1, f);
	b[n] = 0;
	fclose(f);
	return b;
}

/* every line well formed; mindig = 4 or 8 */
static void lines(const char *name, const char *t, int mindig, int zero)
{
	for (const char *l = t; *l; ) {
		const char *e = strchr(l, '\n');
		if (!e) { FAIL("%s: last line unterminated", name); return; }
		const char *p = l;
		while (*p == ' ') p++;
		if ((p - l) % 2) FAIL("%s: odd indent: %.40s", name, l);
		const char *dash = strchr(p, '-');
		const char *col = strstr(p, " : ");
		if (!dash || !col || dash > col || col > e) { FAIL("%s: malformed: %.60s", name, l); l = e + 1; continue; }
		int d1 = (int)(dash - p), d2 = (int)(col - dash - 1);
		if (d1 < mindig || d2 < mindig || d1 != d2) FAIL("%s: widths %d/%d: %.60s", name, d1, d2, l);
		unsigned long long s = strtoull(p, NULL, 16), en = strtoull(dash + 1, NULL, 16);
		if (zero && (s || en)) FAIL("%s: a user sees an address: %.60s", name, l);
		if (!zero && en < s) FAIL("%s: end before start: %.60s", name, l);
		l = e + 1;
	}
}

static void check_root(void)
{
	char *io = slurp("/proc/ioports"), *mem = slurp("/proc/iomem");
	if (!io) { FAIL("no /proc/ioports"); return; }
	if (!mem) { FAIL("no /proc/iomem"); return; }
	lines("ioports", io, 4, 0);
	lines("iomem", mem, 8, 0);
	if (!strstr(mem, " : System RAM\n")) FAIL("iomem: no System RAM");
#if defined(__x86_64__) || defined(__i386__)
	int pci = 0;
	for (const char *l = io; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL)
		if (*l != ' ' && strstr(l, " : PCI") && strstr(l, " : PCI") < strchr(l, '\n')) pci = 1;
	if (!pci) FAIL("ioports: no top-level PCI range");
	if (!strstr(io, "0060-0060 : keyboard\n")) FAIL("ioports: no 0060-0060 : keyboard");
#endif
	DIR *d = opendir("/sys/bus/pci/devices");
	struct dirent *de;
	while (d && (de = readdir(d))) {
		if (de->d_name[0] == '.') continue;
		char p[300];
		snprintf(p, sizeof p, "/sys/bus/pci/devices/%s/resource", de->d_name);
		FILE *f = fopen(p, "r");
		if (!f) continue;
		unsigned long long s, e, fl;
		int idx = 0;
		while (fscanf(f, "%llx %llx %llx", &s, &e, &fl) == 3) {
			if (s && idx < 7 && (fl & 0x300) && !(fl & 0x10)) {   /* a BAR or ROM, not a fixed legacy range */
				char want[320];
				int io_r = (fl & 0x100) != 0;
				snprintf(want, sizeof want, io_r ? "%04llx-%04llx : %s\n" : "%08llx-%08llx : %s\n", s, e, de->d_name);
				if (!strstr(io_r ? io : mem, want)) FAIL("%s: no line %.*s", io_r ? "ioports" : "iomem", (int)strlen(want) - 1, want);
			}
			idx++;
		}
		fclose(f);
	}
	if (d) closedir(d);
}

int main(void)
{
	check_root();
	pid_t c = fork();
	if (c == 0) {
		if (setuid(1000) != 0) _exit(2);
		char *io = slurp("/proc/ioports"), *mem = slurp("/proc/iomem");
		if (!io || !mem) { printf("FAIL a user cannot read them\n"); _exit(1); }
		lines("ioports (user)", io, 4, 1);
		lines("iomem (user)", mem, 8, 1);
		_exit(bad);
	}
	int st = 0;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) bad = 1;
	printf("%s\n", bad ? "FAIL" : "OK");
	return bad;
}
