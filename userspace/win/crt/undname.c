/* SPDX-License-Identifier: EUPL-1.2 */
/* undname.c: decorated C++ names as text, for type_info::name() */
#include "crt.h"

struct out { char *b; SIZE_T n, max; };
static void put(struct out *o, const char *s, SIZE_T n)
{
	for (; n; n--, s++) { if (o->n + 1 < o->max) o->b[o->n] = *s; o->n++; }
}
static void puts_(struct out *o, const char *s) { put(o, s, strlen(s)); }

/* "name@scope@outer@@": the innermost comes first in the decorated name and last in the text */
static const char *scoped(struct out *o, const char *s)
{
	const char *part[32], *end[32];
	int n = 0;
	while (*s && *s != '@') {
		const char *e = strchr(s, '@');
		if (!e || n == 32 || *s == '?' || (*s >= '0' && *s <= '9')) return NULL;       /* a template, a scope without a name, a repetition */
		part[n] = s;
		end[n++] = e;
		s = e + 1;
	}
	for (int i = n; i--; ) { put(o, part[i], end[i] - part[i]); if (i) puts_(o, "::"); }
	return *s == '@' ? s + 1 : NULL;
}

/* flags as in UnDecorateSymbolName; 0x2000: `name` is a type, not a symbol */
EXPORT char *__cdecl __unDNameEx(char *out, const char *name, int max, void *(__cdecl *get)(SIZE_T), void (__cdecl *put_back)(void *), char *(__cdecl *param)(LONG), USHORT flags)
{
	(void)put_back; (void)param;
	if (!name) return NULL;
	for (int turn = 0; ; turn++) {
		struct out o = { out, 0, out ? (SIZE_T)max : 0 };
		const char *s = name;
		BOOL ok = FALSE;
		if (flags & 0x2000 && s[0] == '?' && s[1] == 'A') {
			static const struct { char c, text[8]; } kinds[] = { { 'V', "class " }, { 'U', "struct " }, { 'T', "union " }, { 'W', "enum " } };
			for (ULONG i = 0; i < COUNT(kinds); i++) if (s[2] == kinds[i].c) {
				s += 3 + (s[2] == 'W' && s[3] >= '0' && s[3] <= '7');
				if (!(flags & 0x8000)) puts_(&o, kinds[i].text);
				ok = (s = scoped(&o, s)) != NULL && !*s;
				break;
			}
		}
		if (!ok) { o.n = 0; puts_(&o, name); }  /* not known here: as it is, which is what the documentation promises */
		if (out) { if (o.max) o.b[min(o.n, o.max - 1)] = 0; return out; }
		if (turn || !get || !(out = get(o.n + 1))) return NULL;
		max = (int)o.n + 1;
	}
}
EXPORT char *__cdecl __unDName(char *out, const char *name, int max, void *(__cdecl *get)(SIZE_T), void (__cdecl *put_back)(void *), USHORT flags)
{
	return __unDNameEx(out, name, max, get, put_back, NULL, flags);
}
