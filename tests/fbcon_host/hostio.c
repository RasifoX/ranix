/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* what model.c needs of the host's C library */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int  console_model(int runs, long only);
void *host_alloc(unsigned long n)
{
	void *p = malloc(n);
	if (!p) abort();
	memset(p, 0xA5, n);
	return p;
}
void host_free(void *p) { free(p); }
void host_say(const char *f, ...)
{
	va_list ap;
	va_start(ap, f);
	vprintf(f, ap);
	va_end(ap);
}
void host_exit(int rc) { fflush(stdout); exit(rc); }
int  main(int n, char **v) { return console_model(n > 1 ? atoi(v[1]) : 400, n > 2 ? atol(v[2]) : -1); }
