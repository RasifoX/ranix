/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* uname for the Ranix images, in place of BusyBox's applet: the same options
 * (-a -s -n -r -v -m -p -i -o), but the operating system (-o) is what the
 * kernel says it is. BusyBox printed a "Linux" built into it, so uname -a on
 * Ranix ended in "Linux". A process the kernel shows as Linux (the userland
 * launcher's PR_RANIX_UNAME_LINUX) still reads "Linux" there, as before. */
#include <stdio.h>
#include <string.h>
#include <sys/utsname.h>

int main(int argc, char **argv)
{
	enum { S = 1, N = 2, R = 4, V = 8, M = 16, P = 32, I = 64, O = 128 };
	int f = 0;
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		if (!strcmp(a, "--help")) {
			puts("Usage: uname [-asnrvmpio]\n\nPrint system information\n\n"
			     "\t-a\tPrint all\n\t-s\tKernel name\n\t-n\tNetwork node name\n\t-r\tKernel release\n"
			     "\t-v\tKernel version\n\t-m\tMachine (hardware) name\n\t-p\tProcessor type\n"
			     "\t-i\tHardware platform\n\t-o\tOperating system");
			return 0;
		}
		if (!strcmp(a, "--all")) a = "-a";
		else if (!strcmp(a, "--kernel-name")) a = "-s";
		else if (!strcmp(a, "--nodename")) a = "-n";
		else if (!strcmp(a, "--kernel-release")) a = "-r";
		else if (!strcmp(a, "--kernel-version")) a = "-v";
		else if (!strcmp(a, "--machine")) a = "-m";
		else if (!strcmp(a, "--processor")) a = "-p";
		else if (!strcmp(a, "--hardware-platform")) a = "-i";
		else if (!strcmp(a, "--operating-system")) a = "-o";
		if (a[0] != '-' || !a[1]) { fprintf(stderr, "uname: invalid argument '%s'\n", a); return 1; }
		for (const char *c = a + 1; *c; c++) {
			switch (*c) {
			case 'a': f |= S | N | R | V | M | O; break;   /* as BusyBox: -p and -i only when asked */
			case 's': f |= S; break; case 'n': f |= N; break; case 'r': f |= R; break;
			case 'v': f |= V; break; case 'm': f |= M; break; case 'p': f |= P; break;
			case 'i': f |= I; break; case 'o': f |= O; break;
			default: fprintf(stderr, "uname: invalid option -- '%c'\n", *c); return 1;
			}
		}
	}
	if (!f) f = S;
	struct utsname u;
	if (uname(&u) != 0) { perror("uname"); return 1; }
	const char *os = strcmp(u.sysname, "Linux") == 0 ? "Linux" : u.sysname;
	const char *v[] = { u.sysname, u.nodename, u.release, u.version, u.machine, "unknown", "unknown", os };
	int first = 1;
	for (int b = 0; b < 8; b++) {
		if (!(f & (1 << b))) continue;
		printf("%s%s", first ? "" : " ", v[b]);
		first = 0;
	}
	putchar('\n');
	return 0;
}
