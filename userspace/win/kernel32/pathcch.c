/* SPDX-License-Identifier: EUPL-1.2 */
/* pathcch.c: the path functions that know the size of the buffer (PathCch...) */
#include "k32.h"

#define MAX_CCH 0x8000
#define LONG_PATHS 0x01                 /* the flags of PathCchCanonicalizeEx */
#define LONG_AWARE 0x02
#define NOT_LONG_AWARE 0x04
#define KEEP_SEGMENTS 0x08
#define EXTENDED 0x10
#define END_SLASH 0x20
#define FORWARD_TOO 0x40
#define TOO_SMALL HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER)
#define TOO_LONG HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE)

static BOOL letter(WCHAR c) { return (c | 32) >= 'a' && (c | 32) <= 'z'; }
static BOOL drive(const WCHAR *p) { return letter(p[0]) && p[1] == ':'; }
static BOOL extended(const WCHAR *p) { return p[0] == '\\' && p[1] == '\\' && p[2] == '?' && p[3] == '\\'; }
static BOOL unc_word(const WCHAR *p) { return (p[0] | 32) == 'u' && (p[1] | 32) == 'n' && (p[2] | 32) == 'c' && p[3] == '\\'; }
/* behind "server\share\" */
static const WCHAR *share(const WCHAR *p) { for (int n = 0; *p; p++) if (*p == '\\' && ++n == 2) return p + 1; return p; }
/* behind the root, or NULL when there is none */
static const WCHAR *root(const WCHAR *p)
{
	if (extended(p)) {
		if (unc_word(p + 4)) return share(p + 8);
		if (drive(p + 4)) return p + 6 + (p[6] == '\\');
		if (!wcsncmp(p + 4, L"Volume{", 7)) { for (p += 11; *p && *p != '\\'; p++) ; return p + (*p == '\\'); }
		return NULL;
	}
	if (p[0] == '\\' && p[1] == '\\') return share(p + 2);
	if (drive(p)) return p + 2 + (p[2] == '\\');
	return *p == '\\' ? p + 1 : NULL;
}
static BOOL bad(const WCHAR *p, SIZE_T n) { return !p || !n || n > MAX_CCH || wcsnlen(p, n) == n; }

/* in[] has room for 8 more characters; the result is built in b */
static HRESULT canon(const WCHAR *in, ULONG f, WCHAR *b, SIZE_T *len)
{
	SIZE_T n = 0, base, pre = 0;
	const WCHAR *p = in, *r;
	BOOL unc = FALSE, plain = TRUE;
	if ((f & LONG_AWARE && f & NOT_LONG_AWARE) || (f & (LONG_AWARE | NOT_LONG_AWARE) && !(f & LONG_PATHS)) || (f & EXTENDED && f & LONG_PATHS)) return E_INVALIDARG;
	/* without its prefix; it comes back when it is needed */
	if (extended(p)) {
		if (unc_word(p + 4)) { p += 8; unc = TRUE; }
		else if (drive(p + 4)) p += 4;
		else plain = FALSE;
	} else if (p[0] == '\\' && p[1] == '\\') { p += 2; unc = TRUE; }
	else plain = drive(p);
	if (unc) { b[n++] = '\\'; b[n++] = '\\'; r = share(p); } else r = root(p);
	while (r && p < r) b[n++] = *p++;
	if (n == 2 && drive(b)) b[n++] = '\\';
	base = n;
	while (*p) {
		const WCHAR *e = p;
		while (*e && *e != '\\') e++;
		SIZE_T k = e - p;
		BOOL slash = *e == '\\';
		if (k == 1 && p[0] == '.') { if (!slash && n > base && b[n - 1] == '\\') n--; }
		else if (k == 2 && p[0] == '.' && p[1] == '.') {
			if (n > base && b[n - 1] == '\\') n--;
			while (n > base && b[n - 1] != '\\') n--;
			if (!slash && n > base) n--;
		} else {
			memcpy(b + n, p, k * 2);
			if (!(f & KEEP_SEGMENTS)) while (k && (p[k - 1] == ' ' || p[k - 1] == '.') && !(k > 1 && p[k - 2] == '*')) k--;
			n += k;
			if (slash) b[n++] = '\\';
		}
		p = e + slash;
	}
	if (!n) b[n++] = '\\';
	if (f & END_SLASH && b[n - 1] != '\\') b[n++] = '\\';
	b[n] = 0;
	if (plain || unc) if (f & EXTENDED || (n >= MAX_PATH && f & LONG_PATHS && !(f & LONG_AWARE))) pre = unc ? 6 : 4;
	if (pre) {
		memmove(b + pre, b, (n + 1) * 2);
		if (unc) memcpy(b, L"\\\\?\\UNC\\", 16); else memcpy(b, L"\\\\?\\", 8);
		n += pre;
	}
	*len = n;
	return (n >= MAX_PATH && !(f & (LONG_PATHS | EXTENDED))) || n >= MAX_CCH ? TOO_LONG : S_OK;
}

/* the joined path in a new buffer */
static HRESULT join(const WCHAR *in, const WCHAR *more, ULONG f, WCHAR **out, SIZE_T *len)
{
	SIZE_T a = in ? wcslen(in) : 0, m = more ? wcslen(more) : 0;
	*out = NULL;
	if (!in && !more) return E_INVALIDARG;
	if (a >= MAX_CCH || m >= MAX_CCH) return TOO_LONG;
	WCHAR *t = mem_get((a + m + 2) * 2), *b = mem_get((a + m + 16) * 2);
	HRESULT e = E_OUTOFMEMORY;
	if (t && b) {
		SIZE_T n = a;
		if (m && (drive(more) || (more[0] == '\\' && more[1] == '\\'))) n = 0;
		else if (m && more[0] == '\\' && in) { const WCHAR *r = root(in); n = r ? r - in : 0; if (n && in[n - 1] == '\\') n--; }
		if (n) memcpy(t, in, n * 2);
		if (n && m && more[0] != '\\' && t[n - 1] != '\\') t[n++] = '\\';
		if (m) memcpy(t + n, more, m * 2);
		t[n + m] = 0;
		if (f & FORWARD_TOO) for (WCHAR *p = t; *p; p++) if (*p == '/') *p = '\\';
		e = canon(t, f, b, len);
	}
	mem_put(t);
	if (e) mem_put(b); else *out = b;
	return e;
}

HRESULT WINAPI PathCchCombineEx(PWSTR out, SIZE_T n, PCWSTR in, PCWSTR more, ULONG f);
EXPORT HRESULT WINAPI PathCchCombineEx(PWSTR out, SIZE_T n, PCWSTR in, PCWSTR more, ULONG f)
{
	WCHAR *b;
	SIZE_T k;
	if (!out || !n || n > MAX_CCH) return E_INVALIDARG;
	HRESULT e = join(in, more, f, &b, &k);
	if (!e && k >= n) e = TOO_SMALL;
	if (!e) memcpy(out, b, (k + 1) * 2); else *out = 0;
	mem_put(b);
	return e;
}
#define FN(ret, name, ...) ret WINAPI name(__VA_ARGS__); EXPORT ret WINAPI name(__VA_ARGS__)
FN(HRESULT, PathCchCombine, PWSTR out, SIZE_T n, PCWSTR in, PCWSTR more) { return PathCchCombineEx(out, n, in, more, 0); }
FN(HRESULT, PathCchCanonicalizeEx, PWSTR out, SIZE_T n, PCWSTR in, ULONG f) { return in ? PathCchCombineEx(out, n, in, NULL, f) : E_INVALIDARG; }
FN(HRESULT, PathCchCanonicalize, PWSTR out, SIZE_T n, PCWSTR in) { return PathCchCanonicalizeEx(out, n, in, 0); }
FN(HRESULT, PathCchAppendEx, PWSTR p, SIZE_T n, PCWSTR more, ULONG f)
{
	WCHAR *b;
	SIZE_T k;
	if (bad(p, n)) return E_INVALIDARG;
	/* unlike in a join, a first "\" is not the root */
	if (more && more[0] == '\\' && more[1] != '\\') more++;
	HRESULT e = join(p, more, f, &b, &k);
	if (!e && k >= n) e = TOO_SMALL;
	if (!e) memcpy(p, b, (k + 1) * 2);
	mem_put(b);
	return e;
}
FN(HRESULT, PathCchAppend, PWSTR p, SIZE_T n, PCWSTR more) { return PathCchAppendEx(p, n, more, 0); }
static HRESULT allocated(PCWSTR in, PCWSTR more, ULONG f, PWSTR *out)
{
	WCHAR *b;
	SIZE_T k;
	if (!out) return E_INVALIDARG;
	*out = NULL;
	HRESULT e = join(in, more, f, &b, &k);
	if (e) return e;
	if ((*out = LocalAlloc(0, (k + 1) * 2))) memcpy(*out, b, (k + 1) * 2);
	mem_put(b);
	return *out ? S_OK : E_OUTOFMEMORY;
}
FN(HRESULT, PathAllocCombine, PCWSTR in, PCWSTR more, ULONG f, PWSTR *out) { return allocated(in, more, f, out); }
FN(HRESULT, PathAllocCanonicalize, PCWSTR in, ULONG f, PWSTR *out) { return in ? allocated(in, NULL, f, out) : E_INVALIDARG; }

FN(HRESULT, PathCchSkipRoot, PCWSTR p, PCWSTR *end)
{
	const WCHAR *r = p && *p && end ? root(p) : NULL;
	if (!r) return E_INVALIDARG;
	*end = r;
	return S_OK;
}
FN(BOOL, PathCchIsRoot, PCWSTR p)
{
	const WCHAR *r = p && *p ? root(p) : NULL;
	/* "C:" is the current directory of the drive, no root */
	return r && !*r && !(r[-1] == ':');
}
FN(HRESULT, PathCchStripToRoot, PWSTR p, SIZE_T n)
{
	WCHAR *r;
	if (bad(p, n)) return E_INVALIDARG;
	r = (WCHAR *)root(p);
	if (!r) { *p = 0; return E_INVALIDARG; }
	if (!*r) return S_FALSE;
	*r = 0;
	return S_OK;
}
FN(HRESULT, PathCchStripPrefix, PWSTR p, SIZE_T n)
{
	if (bad(p, n)) return E_INVALIDARG;
	if (!extended(p)) return S_FALSE;
	if (unc_word(p + 4)) memmove(p + 2, p + 8, (wcslen(p + 8) + 1) * 2);
	else if (drive(p + 4)) memmove(p, p + 4, (wcslen(p + 4) + 1) * 2);
	else return S_FALSE;
	return S_OK;
}
FN(HRESULT, PathCchRemoveFileSpec, PWSTR p, SIZE_T n)
{
	WCHAR *r, *e;
	if (bad(p, n)) return E_INVALIDARG;
	r = (WCHAR *)root(p);
	if (!r) r = p;
	e = p + wcslen(p);
	if (e <= r) return S_FALSE;
	while (e > r && *e != '\\') e--;
	*e = 0;
	return S_OK;
}
FN(HRESULT, PathCchAddBackslashEx, PWSTR p, SIZE_T n, PWSTR *end, SIZE_T *left)
{
	SIZE_T k;
	HRESULT e = S_OK;
	if (bad(p, n)) return E_INVALIDARG;
	k = wcslen(p);
	if (k && p[k - 1] == '\\') e = S_FALSE;
	else if (k + 2 > n) e = TOO_SMALL;
	else { p[k++] = '\\'; p[k] = 0; }
	if (end) *end = p + k;
	if (left) *left = n - k;
	return e;
}
FN(HRESULT, PathCchAddBackslash, PWSTR p, SIZE_T n) { return PathCchAddBackslashEx(p, n, NULL, NULL); }
FN(HRESULT, PathCchRemoveBackslashEx, PWSTR p, SIZE_T n, PWSTR *end, SIZE_T *left)
{
	const WCHAR *r;
	SIZE_T k;
	HRESULT e = S_FALSE;
	if (bad(p, n)) return E_INVALIDARG;
	k = wcslen(p);
	r = root(p);
	if (k && p[k - 1] == '\\' && (!r || p + k > r)) { p[--k] = 0; e = S_OK; }
	if (end) *end = p + k;
	if (left) *left = n - k;
	return e;
}
FN(HRESULT, PathCchRemoveBackslash, PWSTR p, SIZE_T n) { return PathCchRemoveBackslashEx(p, n, NULL, NULL); }
FN(HRESULT, PathCchFindExtension, PCWSTR p, SIZE_T n, PCWSTR *out)
{
	const WCHAR *r = NULL;
	if (out) *out = NULL;
	if (!out || bad(p, n)) return E_INVALIDARG;
	for (; *p; p++) if (*p == '.') r = p; else if (*p == '\\' || *p == ' ') r = NULL;
	*out = r ? r : p;
	return S_OK;
}
FN(HRESULT, PathCchRemoveExtension, PWSTR p, SIZE_T n)
{
	const WCHAR *e;
	HRESULT h = PathCchFindExtension(p, n, &e);
	if (h) return h;
	if (!*e) return S_FALSE;
	*(WCHAR *)e = 0;
	return S_OK;
}
static HRESULT extension(PWSTR p, SIZE_T n, PCWSTR x, BOOL replace)
{
	const WCHAR *e, *c;
	HRESULT h = PathCchFindExtension(p, n, &e);
	if (h) return h;
	if (!x) return E_INVALIDARG;
	if (*x == '.') x++;
	for (c = x; *c; c++) if (*c == '.' || *c == '\\' || *c == ' ') return E_INVALIDARG;
	if (*e && !replace) return S_FALSE;
	SIZE_T at = e - p, k = c - x;
	if (at + (k ? k + 1 : 0) >= n) return TOO_SMALL;
	if (k) { p[at++] = '.'; memcpy(p + at, x, k * 2); }
	p[at + k] = 0;
	return S_OK;
}
FN(HRESULT, PathCchAddExtension, PWSTR p, SIZE_T n, PCWSTR x) { return extension(p, n, x, FALSE); }
FN(HRESULT, PathCchRenameExtension, PWSTR p, SIZE_T n, PCWSTR x) { return extension(p, n, x, TRUE); }
