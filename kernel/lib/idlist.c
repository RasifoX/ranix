/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/lib/idlist.h>
#ifdef HOST_TEST
#include <string.h>
#else
#include <kernel/lib/string.h>
#endif

static char lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c; }

static int same(const char *a, const char *b, unsigned long n, int fold)
{
	for (unsigned long i = 0; i < n; i++)
		if (fold ? lower(a[i]) != lower(b[i]) : a[i] != b[i]) return 0;
	return 1;
}

int idlist_has(const char *list, const char *prefix, const char *value)
{
	unsigned long pl = strlen(prefix), vl = strlen(value);
	int fold = !strcmp(prefix, "gptdisk:") || !strcmp(prefix, "partuuid:");
	for (const char *p = list; *p; ) {
		const char *e = p;
		while (*e && *e != ',') e++;
		unsigned long n = (unsigned long)(e - p);
		if (n == 3 && !memcmp(p, "all", 3)) return 1;
		if (vl && n == pl + vl && !memcmp(p, prefix, pl) && same(p + pl, value, vl, fold)) return 1;
		p = *e ? e + 1 : e;
	}
	return 0;
}
