/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* test_splashpolicy: the kernel's boot screen follows the command line. With
 * "quiet" and no root= (Ranix's own images, booting from an initramfs) it is
 * on; with root= (a distribution, which brings its own plymouth screen) it is
 * off unless ranix.splash=1 asks for it; ranix.splash=0 or ranix.verbose
 * always turns it off. Read from /proc/sys/kernel/ranix_splash ("off ..." or
 * a running state) against /proc/cmdline. On a kernel without a framebuffer
 * the screen is off whatever the line says: then only "off" is accepted when
 * the line wants it off.
 */
#include <stdio.h>
#include <string.h>

static int has(const char *line, const char *key)
{
	size_t k = strlen(key);
	for (const char *p = line; (p = strstr(p, key)); p += k) {
		int start = p == line || p[-1] == ' ';
		char end = p[k];
		if (start && (end == 0 || end == ' ' || end == '\n' || end == '=')) return 1;
	}
	return 0;
}

int main(void)
{
	char line[4096] = "", st[64] = "";
	FILE *f = fopen("/proc/cmdline", "r");
	if (!f || !fgets(line, sizeof line, f)) { printf("FAIL no /proc/cmdline\n"); return 1; }
	fclose(f);
	f = fopen("/proc/sys/kernel/ranix_splash", "r");
	if (!f || !fgets(st, sizeof st, f)) { printf("FAIL no ranix_splash\n"); return 1; }
	fclose(f);
	int on = strncmp(st, "off", 3) != 0;
	int want;
	if (strstr(line, "ranix.splash=1")) want = 1;
	else want = has(line, "quiet") && !has(line, "root") && !has(line, "ranix.verbose") &&
	            !strstr(line, "ranix.splash=0");
	printf("cmdline wants %s, screen %s", want ? "on" : "off", st);
	if (!want && on) { printf("FAIL the boot screen is on against the command line\n"); return 1; }
	if (want && !on) printf("(no framebuffer here: off is accepted)\n");
	printf("OK\n");
	return 0;
}
