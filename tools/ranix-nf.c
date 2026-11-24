// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* ranix-nf WORDS...  — one line to Ranix's firewall control (the setsockopt
 * level 'RANX'): "drop tcp dport 23", "nat masquerade eth1", "flush". With no
 * words, prints the ruleset. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define SOL_RANIX_FILTER 0x52414e58
#define NF_RULE 1

int main(int argc, char **argv)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	if (s < 0) { perror("socket"); return 1; }
	char line[160] = "";
	for (int i = 1; i < argc; i++) {
		if (strlen(line) + strlen(argv[i]) + 2 > sizeof line) { fprintf(stderr, "line too long\n"); return 2; }
		if (i > 1) strcat(line, " ");
		strcat(line, argv[i]);
	}
	if (argc < 2) {
		char out[4096];
		socklen_t n = sizeof out - 1;
		if (getsockopt(s, SOL_RANIX_FILTER, NF_RULE, out, &n)) { perror("getsockopt"); return 1; }
		out[n] = 0;
		fputs(out, stdout);
		return 0;
	}
	if (setsockopt(s, SOL_RANIX_FILTER, NF_RULE, line, (socklen_t)strlen(line))) {
		fprintf(stderr, "%s: %s\n", line, strerror(errno));
		return 1;
	}
	return 0;
}
