/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * host.c: the ELF program inside a Windows process.
 *
 * ntdll maps it, and the ld.so it asks for, into the running process and
 * enters ld.so as execve would (ntdll/unixside.c). So glibc is there with all
 * it needs, and libX11, libGL or ALSA can be opened. main hands a table and
 * control back to ntdll and never returns; its stack stays.
 */
#include <langinfo.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "table.h"

/* argv: our own path, .../win64/unix/host, and the address of ntdll's way back */
int main(int argc, char **argv)
{
	void (*ready)(const rx_unix_t *);
	if (argc != 2) {
		fprintf(stderr, "%s is a part of Windows programs, not a program of its own\n", argv[0]);
		return 2;
	}
	ready = (void (*)(const rx_unix_t *))strtoull(argv[1], NULL, 16);
	char *dir = strdup(argv[0]);
	for (int i = 0; i < 2; i++) *strrchr(dir, '/') = 0;
	/* text between the two sides is always UTF-8 */
	setlocale(LC_CTYPE, "");
	if (strcmp(nl_langinfo(CODESET), "UTF-8")) setlocale(LC_CTYPE, "C.UTF-8");
	ready(unix_table(dir));
	return 1;
}
