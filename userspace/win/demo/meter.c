/* SPDX-License-Identifier: EUPL-1.2 */
/* meter.c: the Linux program of scripts/windemo.sh: a limit into a file, then ten readings, one every 400 ms, into its output */
#include <stdio.h>
#include <unistd.h>

int main(void)
{
	static const int reading[] = { 12, 17, 31, 9, 26, 40, 5, 22, 38, 14 };
	FILE *f = fopen("limit.txt", "w");
	if (!f || fprintf(f, "25\n") < 0 || fclose(f)) { perror("limit.txt"); return 1; }
	fprintf(stderr, "[meter,      ELF, pid %d] limit.txt written, readings follow\n", (int)getpid());
	for (unsigned i = 0; i < sizeof reading / sizeof *reading; i++) {
		if (printf("%d\n", reading[i]) < 0 || fflush(stdout)) { perror("pipe"); return 1; }
		usleep(400000);
	}
	return 0;
}
