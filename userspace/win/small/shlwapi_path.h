/* SPDX-License-Identifier: EUPL-1.2 */
/* shlwapi_path.h: the path functions of shlwapi.c, once with char and once with WCHAR */

static int T(len_)(const CH *p) { int n = 0; while (p[n]) n++; return n; }
/* behind "C:\", "\\server\share\" or "\": what is never taken away */
static CH *T(root_)(const CH *p)
{
	if (p[0] == '\\' && p[1] == '\\') {
		int n = 0;
		for (p += 2; *p; p = NEXT(p)) if (*p == '\\' && ++n == 2) break;
		return (CH *)p + (*p != 0);
	}
	if (p[0] && p[1] == ':') return (CH *)p + 2 + (p[2] == '\\');
	return (CH *)p + (*p == '\\');
}
EXPORT WINBOOL WINAPI T(PathRemoveFileSpec)(CH *p)
{
	CH *cut, *first, *q;
	if (!p) return FALSE;
	cut = first = T(root_)(p);
	for (q = first; *q; q = NEXT(q)) if (*q == '\\' || *q == '/') cut = q;
	if (!*cut) return FALSE;
	*cut = 0;
	return TRUE;
}
EXPORT WINBOOL WINAPI T(PathFileExists)(const CH *p) { return p && ATTR(p) != INVALID_FILE_ATTRIBUTES; }
EXPORT WINBOOL WINAPI T(PathIsDirectory)(const CH *p) { DWORD a = p ? ATTR(p) : INVALID_FILE_ATTRIBUTES; return a != INVALID_FILE_ATTRIBUTES && a & FILE_ATTRIBUTE_DIRECTORY; }
EXPORT WINBOOL WINAPI T(PathIsRelative)(const CH *p) { return !p || !*p || (*p != '\\' && p[1] != ':'); }
EXPORT CH *WINAPI T(PathFindFileName)(const CH *p)
{
	const CH *r = p;
	for (; p && *p; p = NEXT(p)) if ((*p == '\\' || *p == '/' || *p == ':') && p[1] && p[1] != '\\' && p[1] != '/') r = p + 1;
	return (CH *)r;
}
EXPORT CH *WINAPI T(PathFindExtension)(const CH *p)
{
	const CH *r = NULL;
	if (!p) return NULL;
	for (; *p; p = NEXT(p)) if (*p == '.') r = p; else if (*p == '\\' || *p == ' ') r = NULL;
	return (CH *)(r ? r : p);
}
EXPORT void WINAPI T(PathStripPath)(CH *p) { CH *f = T(PathFindFileName)(p); if (f != p) memmove(p, f, (T(len_)(f) + 1) * sizeof(CH)); }
EXPORT void WINAPI T(PathRemoveExtension)(CH *p) { if (p) *T(PathFindExtension)(p) = 0; }
/* only for a name without one; ".exe" if none is given */
EXPORT WINBOOL WINAPI T(PathAddExtension)(CH *p, const CH *e)
{
	static const CH exe[] = { '.', 'e', 'x', 'e', 0 };
	CH *at = T(PathFindExtension)(p);
	if (!p || *at) return FALSE;
	if (!e) e = exe;
	if ((at - p) + T(len_)(e) >= MAX_PATH) return FALSE;
	memcpy(at, e, (T(len_)(e) + 1) * sizeof(CH));
	return TRUE;
}
/* a number at the start of p: decimal, and hexadecimal if it is asked for */
EXPORT WINBOOL WINAPI T(StrToInt64Ex)(const CH *p, STIF_FLAGS f, LONGLONG *o)
{
	ULONGLONG v = 0;
	BOOL minus = FALSE, any = FALSE;
	if (!p || !o || f & ~STIF_SUPPORT_HEX) return FALSE;
	while (*p == ' ' || *p == '\t' || *p == '\n') p++;
	if (*p == '-' || *p == '+') minus = *p++ == '-';
	int base = f & STIF_SUPPORT_HEX && p[0] == '0' && (p[1] | 32) == 'x' ? 16 : 10;
	if (base == 16) { p += 2; minus = FALSE; }
	for (;; p++, any = TRUE) {
		int d = *p >= '0' && *p <= '9' ? *p - '0' : base == 16 && (*p | 32) >= 'a' && (*p | 32) <= 'f' ? (*p | 32) - 'a' + 10 : 16;
		if (d >= base) break;
		v = v * (ULONGLONG)base + (ULONGLONG)d;
	}
	if (any) *o = (LONGLONG)(minus ? 0 - v : v);
	return any;
}
EXPORT WINBOOL WINAPI T(StrToIntEx)(const CH *p, STIF_FLAGS f, int *o) { LONGLONG v; if (!o || !T(StrToInt64Ex)(p, f, &v)) return FALSE; *o = (int)v; return TRUE; }
EXPORT CH *WINAPI T(PathAddBackslash)(CH *p)
{
	int n = p ? T(len_)(p) : MAX_PATH;
	if (n >= MAX_PATH - 1) return NULL;
	if (n && p[n - 1] != '\\') { p[n++] = '\\'; p[n] = 0; }
	return p + n;
}
/* out has room for MAX_PATH and may be in. "." goes, ".." takes the name before it, neither goes above the root */
EXPORT WINBOOL WINAPI T(PathCanonicalize)(CH *out, const CH *in)
{
	CH b[MAX_PATH];
	const CH *p = in, *e;
	int n = 0, base, k;
	if (!out || !in) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
	base = (int)(T(root_)(in) - in);
	if (base >= MAX_PATH - 1) goto wide;
	for (; n < base; n++) b[n] = *p++;
	while (*p) {
		for (e = p; *e && *e != '\\'; e = NEXT(e)) ;
		k = (int)(e - p);
		if (k == 2 && p[0] == '.' && p[1] == '.') {
			while (n > base && b[n - 1] != '\\') n--;
			if (n > base) n--;
		} else if (k && !(k == 1 && *p == '.')) {
			if (n + k + 2 > MAX_PATH) goto wide;
			if (n && b[n - 1] != '\\' && b[n - 1] != ':') b[n++] = '\\';
			memcpy(b + n, p, k * sizeof(CH));
			n += k;
		}
		if (*e && !*++e && n > base) {
			if (n + 2 > MAX_PATH) goto wide;
			b[n++] = '\\';
		}
		p = e;
	}
	if (!n) b[n++] = '\\';
	else if (n == 2 && b[1] == ':') b[n++] = '\\';
	b[n] = 0;
	memcpy(out, b, (n + 1) * sizeof(CH));
	return TRUE;
wide:
	*out = 0;
	SetLastError(ERROR_FILENAME_EXCED_RANGE);
	return FALSE;
}
EXPORT CH *WINAPI T(PathCombine)(CH *out, const CH *dir, const CH *file)
{
	CH b[MAX_PATH];
	int n = 0, k;
	if (!out) return NULL;
	if (!dir && !file) { *out = 0; return NULL; }
	if (!file) file = dir + T(len_)(dir);
	if (dir && *dir && (!*file || T(PathIsRelative)(file) || (file[0] == '\\' && file[1] != '\\'))) {
		n = *file == '\\' ? (int)(T(root_)(dir) - dir) : T(len_)(dir);
		if (n + 2 > MAX_PATH) goto wide;
		memcpy(b, dir, n * sizeof(CH));
		if (*file == '\\') file++;
		if (*file && n && b[n - 1] != '\\') b[n++] = '\\';
	}
	k = T(len_)(file);
	if (n + k + 1 > MAX_PATH) goto wide;
	memcpy(b + n, file, (k + 1) * sizeof(CH));
	return T(PathCanonicalize)(out, b) ? out : NULL;
wide:
	*out = 0;
	return NULL;
}
EXPORT WINBOOL WINAPI T(PathAppend)(CH *p, const CH *more)
{
	if (!p || !more) return FALSE;
	if (more[0] != '\\' || more[1] != '\\') while (*more == '\\') more++;
	return T(PathCombine)(p, p, more) != NULL;
}
/* "C:\dir\" loses the last one, "C:\" keeps it; where the end of the path is then, or that one */
EXPORT CH *WINAPI T(PathRemoveBackslash)(CH *p)
{
	CH *q, *last = NULL;
	if (!p) return NULL;
	for (q = p; *q; q = NEXT(q)) last = q;
	if (!last || *last != '\\') return q;
	if (last < T(root_)(p)) return last;
	*last = 0;
	return last;
}
EXPORT CH *WINAPI T(PathSkipRoot)(const CH *p) { CH *r = p && *p ? T(root_)(p) : NULL; return r == p ? NULL : r; }
EXPORT WINBOOL WINAPI T(PathIsUNC)(const CH *p) { return p && p[0] == '\\' && p[1] == '\\' && p[2] != '?'; }
EXPORT WINBOOL WINAPI T(PathIsRoot)(const CH *p)
{
	if (!p || !*p) return FALSE;
	if (p[0] == '\\' && p[1] == '\\') { int n = 0; for (p += 2; *p; p = NEXT(p)) if (*p == '\\' && (++n == 2 || !p[1])) return FALSE; return TRUE; }
	return (p[0] == '\\' && !p[1]) || (p[1] == ':' && p[2] == '\\' && !p[3]);
}
EXPORT WINBOOL WINAPI T(PathStripToRoot)(CH *p)
{
	if (!p) return FALSE;
	while (!T(PathIsRoot)(p)) if (!T(PathRemoveFileSpec)(p)) return FALSE;
	return TRUE;
}
EXPORT WINBOOL WINAPI T(PathIsFileSpec)(const CH *p) { for (; p && *p; p = NEXT(p)) if (*p == '\\' || *p == ':') return FALSE; return p != NULL; }
EXPORT CH *WINAPI T(PathFindNextComponent)(const CH *p)
{
	if (!p || !*p) return NULL;
	while (*p && *p != '\\') p = NEXT(p);
	if (!*p) return (CH *)p;
	return (CH *)p + 1 + (p[1] == '\\');
}
EXPORT CH *WINAPI T(PathBuildRoot)(CH *p, int d) { if (p && d >= 0 && d < 26) { p[0] = (CH)('A' + d); p[1] = ':'; p[2] = '\\'; p[3] = 0; } return p; }
/* a command line: behind the program's name, which may stand in quotes */
EXPORT CH *WINAPI T(PathGetArgs)(const CH *p)
{
	BOOL in = FALSE;
	for (; p && *p; p = NEXT(p)) {
		if (*p == '"') in = !in;
		else if (*p == ' ' && !in) return (CH *)p + 1;
	}
	return (CH *)p;
}
EXPORT void WINAPI T(PathRemoveArgs)(CH *p)
{
	if (!p) return;
	CH *a = T(PathGetArgs)(p);
	if (*a) { a[-1] = 0; return; }
	if (a > p && a[-1] == ' ') a[-1] = 0;
}
EXPORT void WINAPI T(PathRemoveBlanks)(CH *p)
{
	int n = 0, k;
	if (!p) return;
	while (p[n] == ' ') n++;
	k = T(len_)(p + n);
	memmove(p, p + n, (k + 1) * sizeof(CH));
	while (k && p[k - 1] == ' ') p[--k] = 0;
}
EXPORT WINBOOL WINAPI T(PathRenameExtension)(CH *p, const CH *e)
{
	CH *at = T(PathFindExtension)(p);
	int n = e ? T(len_)(e) : 0;
	if (!p || !e || at - p + n >= MAX_PATH) return FALSE;
	memcpy(at, e, (n + 1) * sizeof(CH));
	return TRUE;
}
/* how much of both is the same, in whole names; "C:\" keeps its backslash */
EXPORT int WINAPI T(PathCommonPrefix)(const CH *a, const CH *b, CH *out)
{
	int n = 0, same = 0;
	if (out) *out = 0;
	if (!a || !b || T(PathIsUNC)(a) != T(PathIsUNC)(b)) return 0;
	for (;; n++) {
		if ((!a[n] || a[n] == '\\') && (!b[n] || b[n] == '\\')) same = n;
		if (!a[n] || !b[n] || UP(a[n]) != UP(b[n])) break;
	}
	if (same == 2 && a[1] == ':' && a[2] == '\\' && b[2] == '\\') same = 3;
	if (out && same < MAX_PATH) { memcpy(out, a, same * sizeof(CH)); out[same] = 0; }
	return same;
}
EXPORT WINBOOL WINAPI T(PathIsPrefix)(const CH *a, const CH *b) { return a && b && T(PathCommonPrefix)(a, b, NULL) == T(len_)(a); }
EXPORT WINBOOL WINAPI T(PathIsSameRoot)(const CH *a, const CH *b)
{
	CH *r = T(PathSkipRoot)(a);
	int n = r ? T(PathCommonPrefix)(a, b, NULL) : 0;
	return r && n + 1 >= (int)(r - a);
}
EXPORT WINBOOL WINAPI T(PathIsURL)(const CH *p)
{
	const CH *q = p;
	if (!p) return FALSE;
	while ((*q | 32) >= 'a' && (*q | 32) <= 'z') q++;
	return q - p >= 2 && *q == ':';          /* one letter is a drive */
}

/* ---- strings ---- */

EXPORT int WINAPI T(StrToInt)(const CH *p) { int v = 0; return T(StrToIntEx)(p, STIF_DEFAULT, &v) ? v : 0; }
EXPORT CH *WINAPI T(StrDup)(const CH *s)
{
	if (!s) return NULL;
	SIZE_T n = ((SIZE_T)T(len_)(s) + 1) * sizeof(CH);
	CH *r = LocalAlloc(LMEM_FIXED, n);
	return r ? memcpy(r, s, n) : NULL;
}
static CH *T(find_)(const CH *s, const CH *w, BOOL any)
{
	if (!s || !w || !*w) return NULL;
	for (; *s; s = NEXT(s)) {
		int i = 0;
		while (w[i] && (any ? UP(s[i]) == UP(w[i]) : s[i] == w[i])) i++;
		if (!w[i]) return (CH *)s;
	}
	return NULL;
}
EXPORT CH *WINAPI T(StrStr)(const CH *s, const CH *w) { return T(find_)(s, w, FALSE); }
EXPORT CH *WINAPI T(StrStrI)(const CH *s, const CH *w) { return T(find_)(s, w, TRUE); }
static BOOL T(among_)(const CH *p, const CH *set) { for (; *set; set = NEXT(set)) if (*set == *p) return TRUE; return FALSE; }
EXPORT int WINAPI T(StrSpn)(const CH *s, const CH *set) { const CH *p = s; if (!s || !set) return 0; while (*p && T(among_)(p, set)) p = NEXT(p); return (int)(p - s); }
EXPORT int WINAPI T(StrCSpn)(const CH *s, const CH *set) { const CH *p = s; if (!s || !set) return 0; while (*p && !T(among_)(p, set)) p = NEXT(p); return (int)(p - s); }
EXPORT WINBOOL WINAPI T(StrTrim)(CH *s, const CH *set)
{
	CH *p = s, *end = s, *q;
	if (!s || !set || !*s) return FALSE;
	while (*p && T(among_)(p, set)) p = NEXT(p);
	for (q = p; *q; q = NEXT(q)) if (!T(among_)(q, set)) end = NEXT(q);
	if (end < p) end = p;
	BOOL did = p != s || *end;
	*end = 0;
	memmove(s, p, (T(len_)(p) + 1) * sizeof(CH));
	return did;
}

/* ---- one value of a key ---- */

EXPORT DWORD WINAPI T(SHGetValue)(HKEY h, const CH *sub, const CH *name, DWORD *type, void *d, DWORD *n)
{
	HKEY k;
	DWORD e = (DWORD)T(RegOpenKeyEx)(h, sub, 0, KEY_QUERY_VALUE, &k);
	if (e) return e;
	e = (DWORD)T(RegQueryValueEx)(k, name, NULL, type, d, n);
	RegCloseKey(k);
	return e;
}
EXPORT DWORD WINAPI T(SHSetValue)(HKEY h, const CH *sub, const CH *name, DWORD type, const void *d, DWORD n)
{
	HKEY k = h;
	DWORD e = sub && *sub ? (DWORD)T(RegCreateKeyEx)(h, sub, 0, NULL, 0, KEY_SET_VALUE, NULL, &k, NULL) : 0;
	if (e) return e;
	e = (DWORD)T(RegSetValueEx)(k, name, 0, type, d, n);
	if (k != h) RegCloseKey(k);
	return e;
}
EXPORT DWORD WINAPI T(SHDeleteValue)(HKEY h, const CH *sub, const CH *name)
{
	HKEY k;
	DWORD e = (DWORD)T(RegOpenKeyEx)(h, sub, 0, KEY_SET_VALUE, &k);
	if (e) return e;
	e = (DWORD)T(RegDeleteValue)(k, name);
	RegCloseKey(k);
	return e;
}
