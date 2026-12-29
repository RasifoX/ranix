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
