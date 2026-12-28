/* SPDX-License-Identifier: EUPL-1.2 */
/* files.c: copying, moving and deleting for programs, and how files look */
#include "shell.h"
#include <commoncontrols.h>

BOOL to_trash(const WCHAR *);
BOOL type_name(const WCHAR *file, WCHAR *out, int n), type_icon(const WCHAR *file, WCHAR *out, int *index);

/* ---- SHFileOperation ----------------------------------------------------------------------------------------------------------------- */

struct op { UINT func; FILEOP_FLAGS f; HWND w; BOOL all, stop; const WCHAR *title; };
static const WCHAR *leaf(const WCHAR *p) { const WCHAR *a = wcsrchr(p, '\\'), *b = wcsrchr(p, '/'); if (b > a) a = b; return a ? a + 1 : p; }
static BOOL is_dir(const WCHAR *p) { DWORD a = GetFileAttributesW(p); return a != INVALID_FILE_ATTRIBUTES && a & FILE_ATTRIBUTE_DIRECTORY; }
static BOOL there(const WCHAR *p) { return GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES; }
static BOOL joined(WCHAR *o, const WCHAR *d, const WCHAR *n) { SIZE_T k = wcslen(d); if (k + wcslen(n) + 2 > MAX_PATH) return FALSE; wcscpy(o, d); if (k && o[k - 1] != '\\') o[k++] = '\\'; wcscpy(o + k, n); return TRUE; }
/* yes? IDNO leaves this one out, IDCANCEL ends the whole operation */
static BOOL ask(struct op *o, const WCHAR *fmt, const WCHAR *what, UINT icon)
{
	WCHAR t[700];
	if (o->all || o->f & FOF_NOCONFIRMATION) return TRUE;
	wfmt(t, COUNT(t), fmt, what);
	t[COUNT(t) - 1] = 0;
	int r = MessageBoxW(o->w, t, o->title, MB_YESNOCANCEL | icon);
	if (r == IDCANCEL) o->stop = TRUE;
	return r == IDYES;
}
static DWORD trouble(struct op *o, const WCHAR *what, DWORD e)
{
	WCHAR m[400] = L"", t[800];
	if (o->f & FOF_NOERRORUI) return e;
	FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, e, 0, m, COUNT(m), NULL);
	wfmt(t, COUNT(t), L"%.260s\n\n%s", what, m);
	t[COUNT(t) - 1] = 0;
	if (MessageBoxW(o->w, t, o->title, MB_OKCANCEL | MB_ICONERROR) == IDCANCEL) o->stop = TRUE;
	return e;
}

/* everything in a directory: one(path, arg) */
typedef DWORD each(struct op *, const WCHAR *from, const WCHAR *to);
static DWORD inside(struct op *o, const WCHAR *dir, const WCHAR *to, each *one)
{
	WCHAR p[MAX_PATH], q[MAX_PATH];
	WIN32_FIND_DATAW d;
	DWORD e = 0;
	if (!joined(p, dir, L"*")) return ERROR_FILENAME_EXCED_RANGE;
	HANDLE h = FindFirstFileW(p, &d);
	if (h == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND ? 0 : GetLastError();
	do {
		if (!wcscmp(d.cFileName, L".") || !wcscmp(d.cFileName, L"..")) continue;
		if (!joined(p, dir, d.cFileName) || (to && !joined(q, to, d.cFileName))) { e = ERROR_FILENAME_EXCED_RANGE; break; }
		e = one(o, p, to ? q : NULL);
	} while (!e && !o->stop && FindNextFileW(h, &d));
	FindClose(h);
	return e;
}
static DWORD remove_one(struct op *o, const WCHAR *p, const WCHAR *to)
{
	DWORD a = GetFileAttributesW(p);
	UNUSED(to);
	if (a == INVALID_FILE_ATTRIBUTES) return GetLastError();
	if (a & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(p, a & ~(DWORD)FILE_ATTRIBUTE_READONLY);
	if (a & FILE_ATTRIBUTE_DIRECTORY) {
		/* a link to a directory goes, what it points to stays */
		if (!(a & FILE_ATTRIBUTE_REPARSE_POINT)) { DWORD e = inside(o, p, NULL, remove_one); if (e || o->stop) return e; }
		return RemoveDirectoryW(p) ? 0 : GetLastError();
	}
	return DeleteFileW(p) ? 0 : GetLastError();
}
static DWORD copy_one(struct op *o, const WCHAR *p, const WCHAR *to)
{
	DWORD a = GetFileAttributesW(p);
	if (a == INVALID_FILE_ATTRIBUTES) return GetLastError();
	if (a & FILE_ATTRIBUTE_DIRECTORY) {
		SIZE_T n = wcslen(p);
		if (!_wcsnicmp(p, to, n) && (to[n] == '\\' || !to[n])) return 0x7d;                      /* DE_DESTSUBTREE: into itself */
		if (!is_dir(to) && !make_dirs(to)) return GetLastError();
		return o->f & FOF_NORECURSION ? 0 : inside(o, p, to, copy_one);
	}
	if (there(to)) {
		if (o->f & FOF_RENAMEONCOLLISION) {
			WCHAR t[MAX_PATH], base[MAX_PATH];
			wcs_copy(base, to, MAX_PATH);
			WCHAR *e = wcsrchr(base, '.');
			if (e && e > leaf(base)) *e = 0; else e = NULL;
			for (int i = 1; i < 10000; i++) { wfmt(t, MAX_PATH, i == 1 ? L"%s - Copy%s%s" : L"%s - Copy (%d)%s%s", base, i == 1 ? (void *)(e ? L"." : L"") : (void *)(ULONG_PTR)i, i == 1 ? (e ? e + 1 : L"") : e ? L"." : L"", e ? e + 1 : L""); if (!there(t)) break; }
			return CopyFileW(p, t, TRUE) ? 0 : GetLastError();
		}
		if (!ask(o, L"There is already a file with the name \"%s\".\n\nReplace it?", leaf(to), MB_ICONWARNING)) return 0;
		DWORD ta = GetFileAttributesW(to);
		if (ta & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(to, ta & ~(DWORD)FILE_ATTRIBUTE_READONLY);
	}
	return CopyFileW(p, to, FALSE) ? 0 : GetLastError();
}
static DWORD move_one(struct op *o, const WCHAR *p, const WCHAR *to)
{
	if (!there(to) || !_wcsicmp(p, to)) { if (MoveFileExW(p, to, 0)) return 0; if (GetLastError() != ERROR_NOT_SAME_DEVICE) return GetLastError(); }
	if (!is_dir(p)) {
		if (there(to) && !ask(o, L"There is already a file with the name \"%s\".\n\nReplace it?", leaf(to), MB_ICONWARNING)) return 0;
		return MoveFileExW(p, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED) ? 0 : GetLastError();
	}
	DWORD e = 0;
	if (is_dir(to) && !_wcsicmp(p, to)) return 0;
	if (!is_dir(to) && !make_dirs(to)) return GetLastError();
	e = inside(o, p, to, move_one);
	if (!e && !o->stop) RemoveDirectoryW(p);
	return e;
}

EXPORT int WINAPI SHFileOperationW(LPSHFILEOPSTRUCTW s)
{
	if (!s || !s->pFrom || s->wFunc < FO_MOVE || s->wFunc > FO_RENAME) return ERROR_INVALID_PARAMETER;
	struct op o = { .func = s->wFunc, .f = s->fFlags, .w = s->fFlags & FOF_SILENT && s->fFlags & FOF_NOCONFIRMATION && s->fFlags & FOF_NOERRORUI ? NULL : s->hwnd,
		.title = s->wFunc == FO_DELETE ? L"Delete" : s->wFunc == FO_COPY ? L"Copy" : s->wFunc == FO_MOVE ? L"Move" : L"Rename" };
	const WCHAR *from = s->pFrom, *to = s->pTo;
	DWORD e = 0;
	int count = 0;
	WCHAR first[MAX_PATH] = { 0 };
	s->fAnyOperationsAborted = FALSE;
	s->hNameMappings = NULL;
	if (o.func != FO_DELETE && (!to || !*to)) return 0x75;
	for (const WCHAR *p = from; *p; p += wcslen(p) + 1) { if (!count++) wcs_copy(first, p, MAX_PATH); }
	if (!count) return 0;
	BOOL wild = wcschr(leaf(first), '*') || wcschr(leaf(first), '?');
	if (o.func == FO_DELETE && !(o.f & FOF_NOCONFIRMATION)) {
		WCHAR t[400];
		if (count == 1 && !wild) wfmt(t, COUNT(t), o.f & FOF_ALLOWUNDO ? L"Move \"%.250s\" to the recycle bin?" : L"Delete \"%.250s\" permanently?", leaf(first));
		else wfmt(t, COUNT(t), o.f & FOF_ALLOWUNDO ? L"Move these %d items to the recycle bin?" : L"Delete these %d items permanently?", count);
		if (MessageBoxW(o.w, t, o.title, MB_YESNO | (o.f & FOF_ALLOWUNDO ? MB_ICONQUESTION : MB_ICONWARNING)) != IDYES) { s->fAnyOperationsAborted = TRUE; return 0; }
		o.all = TRUE;
	}
	/* several files, a pattern or an existing directory: the target is a directory */
	BOOL multi = (o.f & FOF_MULTIDESTFILES) != 0, into = o.func != FO_DELETE && o.func != FO_RENAME && !multi && (count > 1 || wild || is_dir(to));
	for (; *from && !e && !o.stop; from += wcslen(from) + 1) {
		WCHAR full[MAX_PATH], dst[MAX_PATH], tof[MAX_PATH] = { 0 };
		if (!GetFullPathNameW(from, MAX_PATH, full, NULL)) { e = 0x7c; break; }
		SIZE_T n = wcslen(full);
		if (n > 3 && full[n - 1] == '\\') full[n - 1] = 0;
		if (o.func != FO_DELETE) {
			if (multi && !*to) { e = 0x75; break; }
			if (o.func == FO_RENAME && !wcschr(to, '\\') && !wcschr(to, '/')) { wcs_copy(tof, full, MAX_PATH); *(WCHAR *)leaf(tof) = 0; if (wcslen(tof) + wcslen(to) >= MAX_PATH) { e = 0xb7; break; } wcscat(tof, to); }
			else if (!GetFullPathNameW(to, MAX_PATH, tof, NULL)) { e = 0x7c; break; }
			n = wcslen(tof);
			if (n > 3 && tof[n - 1] == '\\') { tof[n - 1] = 0; }
			if (into && !is_dir(tof)) { if (!ask(&o, L"The folder \"%s\" does not exist.\n\nMake it?", tof, MB_ICONQUESTION) && !(o.f & FOF_NOCONFIRMMKDIR)) break; if (!make_dirs(tof)) { e = trouble(&o, tof, GetLastError()); break; } }
		}
		BOOL w = wcschr(leaf(full), '*') || wcschr(leaf(full), '?');
		WIN32_FIND_DATAW d;
		HANDLE h = INVALID_HANDLE_VALUE;
		WCHAR base[MAX_PATH];
		wcs_copy(base, full, MAX_PATH);
		if (w) { h = FindFirstFileW(full, &d); if (h == INVALID_HANDLE_VALUE) { e = ERROR_FILE_NOT_FOUND; break; } *(WCHAR *)leaf(base) = 0; }
		do {
			if (w) { if (!wcscmp(d.cFileName, L".") || !wcscmp(d.cFileName, L"..")) continue; if (o.f & FOF_FILESONLY && d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue; if (!joined(full, base, d.cFileName)) { e = ERROR_FILENAME_EXCED_RANGE; break; } }
			else if (!there(full)) { e = trouble(&o, full, GetLastError()); break; }
			if (o.func == FO_DELETE) e = o.f & FOF_ALLOWUNDO && to_trash(full) ? 0 : remove_one(&o, full, NULL);
			else {
				if (into) { if (!joined(dst, tof, leaf(full))) { e = ERROR_FILENAME_EXCED_RANGE; break; } } else wcscpy(dst, tof);
				if (o.func == FO_COPY && !_wcsicmp(full, dst) && !(o.f & FOF_RENAMEONCOLLISION)) e = 0x71;                       /* DE_SAMEFILE */
				else if (o.func == FO_RENAME && there(dst) && _wcsicmp(full, dst)) e = ERROR_ALREADY_EXISTS;
				else { if (!into) { WCHAR up[MAX_PATH]; wcs_copy(up, dst, MAX_PATH); WCHAR *k = wcsrchr(up, '\\'); if (k && k - up > 2) { *k = 0; if (!is_dir(up)) make_dirs(up); } } e = o.func == FO_COPY ? copy_one(&o, full, dst) : move_one(&o, full, dst); }
			}
			if (e) e = trouble(&o, full, e);
		} while (w && !e && !o.stop && FindNextFileW(h, &d));
		if (h != INVALID_HANDLE_VALUE) FindClose(h);
		if (multi) to += wcslen(to) + 1;
	}
	if (o.stop) { s->fAnyOperationsAborted = TRUE; if (!e) e = 0; }
	return (int)e;
}
/* a list of strings with an empty one at its end */
static WCHAR *wide_list(const char *s)
{
	SIZE_T n = 0;
	if (!s) return NULL;
	while (s[n]) n += strlen(s + n) + 1;
	int k = MultiByteToWideChar(CP_ACP, 0, s, (int)n + 1, NULL, 0);
	WCHAR *w = mem_get(((SIZE_T)k + 2) * 2);
	if (w) MultiByteToWideChar(CP_ACP, 0, s, (int)n + 1, w, k);
	return w;
}
EXPORT int WINAPI SHFileOperationA(LPSHFILEOPSTRUCTA a)
{
	if (!a) return ERROR_INVALID_PARAMETER;
	AUTOFREE WCHAR *f = wide_list(a->pFrom), *t = wide_list(a->pTo);
	SHFILEOPSTRUCTW s = { .hwnd = a->hwnd, .wFunc = a->wFunc, .pFrom = f, .pTo = t, .fFlags = a->fFlags };
	int r = SHFileOperationW(&s);
	a->fAnyOperationsAborted = s.fAnyOperationsAborted;
	a->hNameMappings = NULL;
	return r;
}
EXPORT void WINAPI SHFreeNameMappings(HANDLE h) { UNUSED(h); }
EXPORT WINBOOL WINAPI SHGetNewLinkInfoW(LPCWSTR to, LPCWSTR dir, LPWSTR out, WINBOOL *prog, UINT f)
{
	WCHAR n[MAX_PATH], t[MAX_PATH + 16];
	if (prog) *prog = FALSE;
	if (f & SHGNLI_PIDL ? !idl_path((LPCITEMIDLIST)to, n, MAX_PATH) : (wcs_copy(n, to, MAX_PATH), 0)) return FALSE;
	WCHAR b[MAX_PATH];
	wcs_copy(b, leaf(n), MAX_PATH);
	WCHAR *e = wcsrchr(b, '.');
	if (e) *e = 0;
	for (int i = 1; i < 1000; i++) { if (i == 1) wfmt(t, COUNT(t), L"%s\\%s.lnk", dir, b); else wfmt(t, COUNT(t), L"%s\\%s (%d).lnk", dir, b, i); t[MAX_PATH - 1] = 0; if (!there(t)) { wcscpy(out, t); return TRUE; } }
	return FALSE;
}
EXPORT int WINAPI PathCleanupSpec(PCWSTR dir, PWSTR s) { int r = 0; UNUSED(dir); for (; *s; s++) if (*s < 32 || wcschr(L"\\/:*?\"<>|", *s)) { *s = '-'; r |= PCS_REPLACEDCHAR; } return r; }
EXPORT WINBOOL WINAPI PathYetAnotherMakeUniqueName(PWSTR out, PCWSTR dir, PCWSTR s, PCWSTR l)
{
	WCHAR b[MAX_PATH], t[MAX_PATH + 16];
	const WCHAR *n = l ? l : s;
	wcs_copy(b, n, MAX_PATH);
	WCHAR *e = wcsrchr(b, '.');
	const WCHAR *x = wcsrchr(n, '.');
	if (e) *e = 0;
	for (int i = 1; i < 10000; i++) { if (i == 1) wfmt(t, COUNT(t), L"%s\\%s", dir, n); else wfmt(t, COUNT(t), L"%s\\%s (%d)%s", dir, b, i, x ? x : L""); t[MAX_PATH - 1] = 0; if (!there(t)) { wcscpy(out, t); return TRUE; } }
	return FALSE;
}
EXPORT WINBOOL WINAPI PathMakeUniqueName(PWSTR out, UINT n, PCWSTR t, PCWSTR l, PCWSTR dir) { WCHAR p[MAX_PATH]; if (!PathYetAnotherMakeUniqueName(p, dir ? dir : L".", t, l) || wcslen(p) >= n) return FALSE; wcscpy(out, p); return TRUE; }
EXPORT int WINAPI PathResolve(PWSTR p, PZPCWSTR d, UINT f) { WCHAR t[MAX_PATH], *part; UNUSED(f); if (GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES && GetFullPathNameW(p, MAX_PATH, t, NULL)) { wcscpy(p, t); return 1; } if (SearchPathW(d && *d ? *d : NULL, p, L".exe", MAX_PATH, t, &part)) { wcscpy(p, t); return 1; } return 0; }

/* ---- the pictures of the shell, drawn for the size that is wanted -------------------------------------------------------------- */

static double sq(double v) { return v * v; }
static double root(double v) { __asm__("sqrtsd %0, %0" : "+x"(v)); return v; }
static BOOL box(double x, double y, double l, double t, double r, double b, double k)
{
	if (x < l || x > r || y < t || y > b) return FALSE;
	double dx = x < l + k ? l + k - x : x > r - k ? x - r + k : 0, dy = y < t + k ? t + k - y : y > b - k ? y - b + k : 0;
	return dx <= 0 || dy <= 0 || sq(dx) + sq(dy) <= sq(k);
}
enum { P_FILE, P_TEXT, P_PICTURE, P_SOUND, P_PROGRAM, P_FOLDER, P_OPEN, P_DISK, P_CD, P_NET, P_COMPUTER, P_DESKTOP, P_BIN, P_BINFULL, P_SEARCH, P_HELP, P_LINK, P_SHARE, P_LOCK, P_PRINTER, P_ARCHIVE, P_CODE, P_KINDS };
static uint32_t sheet(double x, double y)
{
	if (!box(x, y, .17, .05, .83, .95, .03)) return 0;
	if (x > .61 && y < .27 && x - .61 > y - .05) return 0;
	if (x > .61 && y < .27) return 0xffc4cbd3;
	return x < .19 || x > .81 || y < .07 || y > .93 ? 0xff98a2ad : 0xfffdfdfd;
}
static uint32_t pic(int k, double x, double y)
{
	uint32_t s;
	switch (k) {
	case P_TEXT: case P_FILE: case P_CODE:
		if (!(s = sheet(x, y)) || s != 0xfffdfdfd) return s;
		if (k == P_FILE) return s;
		for (int i = 0; i < 6; i++) if (y > .32 + i * .095 && y < .36 + i * .095 && x > .27 + (k == P_CODE ? (i % 3) * .06 : 0) && x < (i == 5 ? .52 : .73)) return k == P_CODE && i % 2 ? 0xff2d9d5c : 0xff7e93a8;
		return s;
	case P_PICTURE:
		if (!box(x, y, .06, .16, .94, .84, .03)) return 0;
		if (x < .10 || x > .90 || y < .20 || y > .80) return 0xfff6f6f6;
		if (sq(x - .70) + sq(y - .35) < sq(.07)) return 0xffffd54a;
		if (y > .78 - (x < .42 ? (x - .10) * 1.05 : (.74 - x) * 1.05) || y > .78 - (x < .68 ? (x - .40) * .8 : (.96 - x) * .8)) return 0xff3e9b57;
		return 0xff7cc4f0;
	case P_SOUND:
		if (!(s = sheet(x, y)) || s != 0xfffdfdfd) return s;
		if (sq(x - .40) + sq((y - .74) * 1.25) < sq(.105) || (x > .455 && x < .505 && y > .36 && y < .75) || (x >= .455 && x < .68 && y > .36 + (x - .455) * .35 && y < .46 + (x - .455) * .35)) return 0xff0078d7;
		return s;
	case P_PROGRAM:
		if (!box(x, y, .06, .14, .94, .86, .02)) return 0;
		if (x < .085 || x > .915 || y < .165 || y > .835) return 0xff5a6b7b;
		return y < .30 ? 0xff0078d7 : box(x, y, .15, .38, .45, .56, .01) ? 0xff9cc7ec : box(x, y, .15, .63, .45, .76, .01) ? 0xffcfd8e0 : box(x, y, .53, .38, .85, .76, .01) ? 0xffe3e8ec : 0xffffffff;
	case P_FOLDER: case P_OPEN: case P_SHARE:
		if (k == P_OPEN && y > .42) { double l = .02 + (.86 - y) * .30; return x > l && x < l + .86 && y < .86 ? 0xffffd873 : box(x, y, .06, .14, .88, .86, .02) ? 0xffd99a26 : 0; }
		if (box(x, y, .05, .28, .95, .86, .03)) return y < .34 ? 0xffffe9ae : 0xffffd15c;
		return box(x, y, .05, .15, .43, .40, .03) ? 0xffe5a631 : 0;
	case P_DISK: case P_NET:
		if (!box(x, y, .06, k == P_NET ? .22 : .34, .94, k == P_NET ? .58 : .70, .05)) return k == P_NET && ((x > .47 && x < .53 && y > .5 && y < .82) || (y > .78 && y < .84 && x > .15 && x < .85)) ? 0xff3e9b57 : 0;
		if (k == P_NET) y += .12;
		return sq(x - .84) + sq(y - .61) < sq(.03) ? 0xff39c45e : y > .52 ? 0xffb9c2cb : 0xffd9dfe5;
	case P_CD: { double r = root(sq(x - .5) + sq(y - .5)); return r > .46 || r < .06 ? 0 : r < .14 ? 0xffe8ecef : r > .43 ? 0xff97a2ad : (x - .5) * (y - .5) > 0 ? 0xffc9d2da : 0xffb3d7ee; }
	case P_COMPUTER: case P_DESKTOP:
		if (box(x, y, .05, .14, .95, .72, .03)) return x < .09 || x > .91 || y < .18 || y > .68 ? 0xff47545f : k == P_DESKTOP && y > .62 ? 0xff27313a : 0xff2d9fe3;
		return (x > .42 && x < .58 && y < .82) || (x > .28 && x < .72 && y > .81 && y < .86) ? 0xff7d8a96 : 0;
	case P_BIN: case P_BINFULL: {
		double e = (y - .2) * .12;
		if (k == P_BINFULL && y > .06 && y < .24 && sq((x - .5) / .28) + sq((y - .24) / .17) < 1) return x < .5 ? 0xfff4f4f4 : 0xffdbe3ea;
		if (y < .2 || y > .92 || x < .18 + e || x > .82 - e) return 0;
		if (y < .26) return 0xffa9bccb;
		double t = (x - .5) / (.32 - e);
		return (t > -.55 && t < -.45) || (t > -.05 && t < .05) || (t > .45 && t < .55) ? 0xff86a6bd : 0xffd2e3ef;
	}
	case P_SEARCH: { double r = root(sq(x - .40) + sq(y - .40)); if (r < .32 && r > .25) return 0xff4a5a68; if (r <= .25) return 0xffd5ecfa; double d = (x - y) * .7071, a = (x + y) * .7071; return d > -.055 && d < .055 && a > .90 && a < 1.26 ? 0xff4a5a68 : 0; }
	case P_LINK: if (!box(x, y, .05, .55, .45, .95, .02)) return 0; return x < .07 || x > .43 || y < .57 || y > .93 ? 0xff98a2ad : (x > .14 && x < .22 && y > .72 && y < .88) || (y > .68 && y < .76 && x > .14 && x < .30) || (x > .27 && x < .39 && y > .62 + (x - .27) * .8 && y < .82 - (x - .27) * .8) ? 0xff0067c0 : 0xffffffff;
	case P_LOCK: { double r = root(sq(x - .5) + sq(y - .40)); return box(x, y, .20, .42, .80, .90, .04) ? 0xfff0b429 : y < .42 && r > .16 && r < .23 ? 0xff7d8a96 : 0; }
	case P_PRINTER: if (box(x, y, .26, .10, .74, .40, .01) || box(x, y, .26, .62, .74, .92, .01)) return 0xfff4f4f4; return box(x, y, .06, .36, .94, .74, .04) ? 0xff66747f : 0;
	case P_ARCHIVE: if (!box(x, y, .12, .10, .88, .92, .03)) return 0; return x > .44 && x < .56 ? ((int)(y * 16) % 2 ? 0xff5a4a2b : 0xffd8c9a0) : 0xffffcf5c;
	case P_HELP: { double r = root(sq(x - .5) + sq(y - .5)); if (r > .46) return 0; double d = root(sq(x - .5) + sq(y - .37)); return sq(x - .5) + sq(y - .75) < sq(.055) || (x > .46 && x < .54 && y > .5 && y < .63) || (d > .09 && d < .17 && !(x < .5 && y > .40)) ? 0xffffffff : 0xff0078d7; }
	}
	return 0;
}
/* over: a second picture on top (an arrow for a link), -1 = none */
static HICON paint(int kind, int over, int s)
{
	BITMAPV5HEADER h = { .bV5Size = sizeof h, .bV5Width = s, .bV5Height = -s, .bV5Planes = 1, .bV5BitCount = 32, .bV5Compression = BI_BITFIELDS, .bV5RedMask = 0xff0000, .bV5GreenMask = 0xff00, .bV5BlueMask = 0xff, .bV5AlphaMask = 0xff000000 };
	DWORD *p;
	HBITMAP c = CreateDIBSection(NULL, (BITMAPINFO *)&h, DIB_RGB_COLORS, (void **)&p, NULL, 0), m = CreateBitmap(s, s, 1, 1, NULL);
	HICON r = NULL;
	if (c && m) {
		for (int y = 0; y < s; y++) for (int x = 0; x < s; x++) {
			unsigned v[3] = { 0 }, a = 0;
			for (int k = 0; k < 16; k++) {
				double fx = (x + (k % 4 + .5) / 4) / s, fy = (y + (k / 4 + .5) / 4) / s;
				uint32_t q = over >= 0 ? pic(over, fx, fy) : 0;
				if (!q) q = pic(kind, fx, fy);
				if (q) { a++; for (int i = 0; i < 3; i++) v[i] += q >> (8 * i) & 255; }
			}
			p[y * s + x] = a ? (a * 255 / 16) << 24 | (v[2] / a) << 16 | (v[1] / a) << 8 | v[0] / a : 0;
		}
		ICONINFO i = { .fIcon = TRUE, .hbmMask = m, .hbmColor = c };
		r = CreateIconIndirect(&i);
	}
	if (c) DeleteObject(c);
	if (m) DeleteObject(m);
	return r;
}

/* ---- what picture a file has ---------------------------------------------------------------------------------------------------------- */

static int kind_of(const WCHAR *path, DWORD a)
{
	static const struct { const WCHAR *e; int k; } t[] = { { L".exe .com .scr .msi", P_PROGRAM }, { L".txt .log .md .rtf .doc .docx .pdf .ini .inf .cfg .nfo", P_TEXT }, { L".png .jpg .jpeg .gif .bmp .ico .tif .tiff .webp .svg", P_PICTURE },
		{ L".wav .mp3 .ogg .flac .mid .midi .m4a .wma .avi .mp4 .mkv .webm .mov .wmv", P_SOUND }, { L".zip .7z .rar .gz .xz .bz2 .tar .cab .zst .tgz .iso .wad", P_ARCHIVE }, { L".c .h .cpp .hpp .py .js .cs .java .html .htm .xml .json .css .bat .cmd .ps1 .sh .lua .rs .go", P_CODE } };
	if (a != INVALID_FILE_ATTRIBUTES && a & FILE_ATTRIBUTE_DIRECTORY) {
		if (path[0] && path[1] == ':' && (!path[2] || !path[3])) { WCHAR r[4] = { path[0], ':', '\\', 0 }; UINT d = GetDriveTypeW(r); return d == DRIVE_CDROM ? P_CD : d == DRIVE_REMOTE ? P_NET : P_DISK; }
		return P_FOLDER;
	}
	const WCHAR *e = wcsrchr(leaf(path), '.');
	SIZE_T n = e ? wcslen(e) : 0;
	for (int i = 0; n > 1 && i < COUNT(t); i++) for (const WCHAR *s = t[i].e; *s; ) { const WCHAR *b = wcschr(s, ' '); SIZE_T l = b ? (SIZE_T)(b - s) : wcslen(s); if (l == n && !_wcsnicmp(s, e, n)) return t[i].k; s += l + (b != NULL); }
	return P_FILE;
}
void icon_files(const WCHAR *path, WCHAR *file, int *index)
{
	const WCHAR *e = wcsrchr(leaf(path), '.');
	*index = 0;
	*file = 0;
	if (e && (!_wcsicmp(e, L".exe") || !_wcsicmp(e, L".ico") || !_wcsicmp(e, L".scr") || !_wcsicmp(e, L".cur"))) wcs_copy(file, path, MAX_PATH);
	else if (e) type_icon(path, file, index);
}
static HICON icon_for(const WCHAR *path, DWORD a, int s, BOOL link, BOOL open)
{
	WCHAR f[MAX_PATH];
	int i = 0;
	HICON h = NULL;
	if (!(a != INVALID_FILE_ATTRIBUTES && a & FILE_ATTRIBUTE_DIRECTORY)) { icon_files(path, f, &i); if (*f && PrivateExtractIconsW(f, i, s, s, &h, NULL, 1, 0) == 1 && h) return h; }
	int k = kind_of(path, a);
	return paint(k == P_FOLDER && open ? P_OPEN : k, link ? P_LINK : -1, s);
}

/* the system's image lists, for lists of files: comctl32 keeps them */
static struct { HIMAGELIST l[2]; struct { WCHAR *key; } *seen; int n; } sys;
static CRITICAL_SECTION sys_lock = { .DebugInfo = (void *)-1, .LockCount = -1 };
static HIMAGELIST (WINAPI *il_create)(int, int, UINT, int, int);
static int (WINAPI *il_icon)(HIMAGELIST, int, HICON);
static HICON (WINAPI *il_get)(HIMAGELIST, int, UINT);
static BOOL sys_lists(void)
{
	if (sys.l[1]) return TRUE;
	HMODULE m = LoadLibraryW(L"comctl32.dll");
	if (!m) return FALSE;
	*(FARPROC *)&il_create = GetProcAddress(m, "ImageList_Create");
	*(FARPROC *)&il_icon = GetProcAddress(m, "ImageList_ReplaceIcon");
	*(FARPROC *)&il_get = GetProcAddress(m, "ImageList_GetIcon");
	if (!il_create || !il_icon) return FALSE;
	sys.l[0] = il_create(GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), ILC_COLOR32 | ILC_MASK, 0, 64);
	sys.l[1] = il_create(GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), ILC_COLOR32 | ILC_MASK, 0, 64);
	return sys.l[0] && sys.l[1];
}
static int sys_index(const WCHAR *path, DWORD a, BOOL link, BOOL open)
{
	WCHAR key[MAX_PATH + 32], f[MAX_PATH];
	int i = 0, r = -1;
	*f = 0;
	if (!(a != INVALID_FILE_ATTRIBUTES && a & FILE_ATTRIBUTE_DIRECTORY)) icon_files(path, f, &i);
	if (*f && GetFileAttributesW(f) == INVALID_FILE_ATTRIBUTES) *f = 0;
	if (*f) wfmt(key, COUNT(key), L"%s,%d,%d", f, i, link); else wfmt(key, COUNT(key), L"*%d,%d,%d", kind_of(path, a), link, open);
	EnterCriticalSection(&sys_lock);
	if (sys_lists()) {
		for (int k = 0; k < sys.n && r < 0; k++) if (!_wcsicmp(sys.seen[k].key, key)) r = k;
		if (r < 0) {
			void *g = mem_grow(sys.seen, ((SIZE_T)sys.n + 1) * sizeof *sys.seen);
			WCHAR *d = g ? wcs_dup(key) : NULL;
			if (g) sys.seen = g;
			if (d) {
				HICON b = icon_for(path, a, GetSystemMetrics(SM_CXICON), link, open), s = icon_for(path, a, GetSystemMetrics(SM_CXSMICON), link, open);
				r = il_icon(sys.l[0], -1, b);
				il_icon(sys.l[1], -1, s);
				DestroyIcon(b);
				DestroyIcon(s);
				if (r == sys.n) sys.seen[sys.n++].key = d; else mem_put(d);
			}
		}
	}
	LeaveCriticalSection(&sys_lock);
	return r;
}
EXPORT WINBOOL WINAPI Shell_GetImageLists(HIMAGELIST *big, HIMAGELIST *small)
{
	EnterCriticalSection(&sys_lock);
	BOOL r = sys_lists();
	LeaveCriticalSection(&sys_lock);
	if (big) *big = sys.l[0];
	if (small) *small = sys.l[1];
	return r;
}
EXPORT HRESULT WINAPI SHGetImageList(int n, REFIID i, void **o) { UNUSED(i); if (!o) return E_INVALIDARG; *o = NULL; if (!Shell_GetImageLists(NULL, NULL)) return E_FAIL; *o = sys.l[n == SHIL_SMALL || n == SHIL_SYSSMALL]; return S_OK; }
EXPORT int WINAPI Shell_GetCachedImageIndexW(PCWSTR f, int i, UINT fl) { UNUSED(i); UNUSED(fl); return sys_index(f, FILE_ATTRIBUTE_NORMAL, FALSE, FALSE); }

static DWORD exe_type(const WCHAR *p)
{
	BYTE b[0x200];
	DWORD n, r = 0;
	HANDLE h = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
	if (h == INVALID_HANDLE_VALUE) return 0;
	if (ReadFile(h, b, 64, &n, NULL) && n == 64 && b[0] == 'M' && b[1] == 'Z') {
		DWORD at;
		memcpy(&at, b + 60, 4);
		if (SetFilePointer(h, (LONG)at, NULL, FILE_BEGIN) == at && ReadFile(h, b, 0x60, &n, NULL) && n == 0x60 && !memcmp(b, "PE\0", 4)) {
			USHORT sub, maj, min;
			memcpy(&sub, b + 0x5c, 2);
			memcpy(&maj, b + 0x48, 2);
			memcpy(&min, b + 0x4a, 2);
			r = MAKELONG(IMAGE_NT_SIGNATURE & 0xffff, sub == IMAGE_SUBSYSTEM_WINDOWS_CUI ? 0 : maj << 8 | min);
		}
	}
	CloseHandle(h);
	return r;
}
EXPORT DWORD_PTR WINAPI SHGetFileInfoW(LPCWSTR path, DWORD a, SHFILEINFOW *o, UINT n, UINT f)
{
	WCHAR p[MAX_PATH] = { 0 };
	if (!path || (o && n < sizeof *o && !(f & SHGFI_EXETYPE))) return 0;
	if (f & SHGFI_PIDL) { if (!idl_path((LPCITEMIDLIST)path, p, MAX_PATH)) return 0; }
	else if (!(f & SHGFI_USEFILEATTRIBUTES) && *path) { if (!GetFullPathNameW(path, MAX_PATH, p, NULL)) return 0; } else wcs_copy(p, path, MAX_PATH);
	if (f & SHGFI_EXETYPE) return f == SHGFI_EXETYPE ? exe_type(p) : 0;
	if (!(f & SHGFI_USEFILEATTRIBUTES)) { a = GetFileAttributesW(p); if (a == INVALID_FILE_ATTRIBUTES) return 0; }
	if (!o) return 0;
	SIZE_T l = wcslen(p);
	BOOL drive = l >= 2 && l <= 3 && p[1] == ':', dir = (a & FILE_ATTRIBUTE_DIRECTORY) != 0, small = (f & SHGFI_SMALLICON) != 0;
	DWORD_PTR r = 1;
	const WCHAR *e = wcsrchr(leaf(p), '.');
	BOOL link = (f & SHGFI_LINKOVERLAY) || (e && !_wcsicmp(e, L".lnk"));
	if (f & SHGFI_DISPLAYNAME) {
		if (drive) { WCHAR v[64] = { 0 }, d[4] = { p[0], ':', '\\', 0 }; if (!GetVolumeInformationW(d, v, 60, NULL, NULL, NULL, NULL, 0) || !*v) wcscpy(v, L"Local Disk"); wfmt(o->szDisplayName, MAX_PATH, L"%s (%c:)", v, p[0]); }
		else wcs_copy(o->szDisplayName, leaf(p), MAX_PATH);
	}
	if (f & SHGFI_TYPENAME) {
		if (drive) wcscpy(o->szTypeName, L"Local Disk");
		else if (dir) wcscpy(o->szTypeName, L"File folder");
		else if (!type_name(p, o->szTypeName, 80)) {
			if (e && !_wcsicmp(e, L".exe")) wcscpy(o->szTypeName, L"Application");
			else if (e && !_wcsicmp(e, L".dll")) wcscpy(o->szTypeName, L"Application extension");
			else if (e && !_wcsicmp(e, L".txt")) wcscpy(o->szTypeName, L"Text Document");
			else if (e && e[1]) { WCHAR u[64]; wcs_copy(u, e + 1, 60); CharUpperW(u); wfmt(o->szTypeName, 80, L"%s File", u); }
			else wcscpy(o->szTypeName, L"File");
		}
	}
	if (f & SHGFI_ATTRIBUTES) {
		DWORD s = SFGAO_FILESYSTEM | SFGAO_CANCOPY | SFGAO_CANMOVE | SFGAO_CANLINK | SFGAO_CANRENAME | SFGAO_CANDELETE | SFGAO_HASPROPSHEET | (dir ? SFGAO_FOLDER | SFGAO_FILESYSANCESTOR | SFGAO_HASSUBFOLDER : SFGAO_STREAM) | (link ? SFGAO_LINK : 0) | (a & FILE_ATTRIBUTE_READONLY ? SFGAO_READONLY : 0) | (a & FILE_ATTRIBUTE_HIDDEN ? SFGAO_HIDDEN : 0);
		o->dwAttributes = f & SHGFI_ATTR_SPECIFIED ? s & o->dwAttributes : s;
	}
	if (f & SHGFI_ICONLOCATION) { int i; icon_files(p, o->szDisplayName, &i); o->iIcon = i; }
	if (f & SHGFI_SYSICONINDEX) { o->iIcon = sys_index(p, a, link, (f & SHGFI_OPENICON) != 0); r = (DWORD_PTR)sys.l[small]; }
	if (f & SHGFI_ICON) {
		o->hIcon = icon_for(p, a, GetSystemMetrics(small ? SM_CXSMICON : SM_CXICON), link, (f & SHGFI_OPENICON) != 0);
		if (!(f & SHGFI_SYSICONINDEX)) o->iIcon = sys_index(p, a, link, (f & SHGFI_OPENICON) != 0);
		if (!o->hIcon) r = 0;
	}
	return r;
}
EXPORT DWORD_PTR WINAPI SHGetFileInfoA(LPCSTR path, DWORD a, SHFILEINFOA *o, UINT n, UINT f)
{
	SHFILEINFOW w = { 0 };
	AUTOFREE WCHAR *p = path && !(f & SHGFI_PIDL) ? wide_of(CP_ACP, path, -1) : NULL;
	UNUSED(n);
	if (o) w.dwAttributes = o->dwAttributes;
	DWORD_PTR r = SHGetFileInfoW(f & SHGFI_PIDL ? (LPCWSTR)path : p, a, o ? &w : NULL, sizeof w, f);
	if (o && r) {
		if (f & (SHGFI_ICON | SHGFI_SYSICONINDEX | SHGFI_ICONLOCATION)) o->iIcon = w.iIcon;
		if (f & SHGFI_ICON) o->hIcon = w.hIcon;
		if (f & SHGFI_ATTRIBUTES) o->dwAttributes = w.dwAttributes;
		if (f & (SHGFI_DISPLAYNAME | SHGFI_ICONLOCATION)) to_ansi(w.szDisplayName, o->szDisplayName, MAX_PATH);
		if (f & SHGFI_TYPENAME) to_ansi(w.szTypeName, o->szTypeName, 80);
	}
	return r;
}

/* ---- ExtractIcon ---------------------------------------------------------------------------------------------------------------------------- */

/* shell32.dll and imageres.dll have their pictures at places many programs know by number */
static int own_picture(const WCHAR *file, int i)
{
	static const signed char at[] = { P_FILE, P_TEXT, P_PROGRAM, P_FOLDER, P_OPEN, P_DISK, P_DISK, P_DISK, P_DISK, P_NET, P_NET, P_CD, P_DISK, P_NET, P_NET, P_COMPUTER, P_PRINTER, P_NET, P_NET, P_FOLDER, P_FOLDER, P_FOLDER, P_SEARCH, P_HELP, P_PROGRAM, P_FOLDER, P_FOLDER, P_LOCK, P_SHARE, P_LINK, P_LINK, P_BIN, P_BINFULL, P_FOLDER, P_DESKTOP, P_PROGRAM, P_FOLDER };
	const WCHAR *n = leaf(file);
	if (_wcsicmp(n, L"shell32.dll") && _wcsicmp(n, L"shell32") && _wcsicmp(n, L"imageres.dll")) return -1;
	if (i < 0) i = -i - 1;
	return i < COUNT(at) ? at[i] : i < 330 ? P_FILE : -1;
}
EXPORT UINT WINAPI ExtractIconExW(LPCWSTR file, int i, HICON *big, HICON *small, UINT n)
{
	WCHAR p[MAX_PATH], *part;
	if (!file) return 0;
	if (own_picture(file, 0) >= 0) {
		UINT k = 0;
		if (i == -1 && !big && !small) return 330;
		for (; k < n; k++) { int q = own_picture(file, i + (i < 0 ? -(int)k : (int)k)); if (q < 0) break; if (big) big[k] = paint(q, -1, GetSystemMetrics(SM_CXICON)); if (small) small[k] = paint(q, -1, GetSystemMetrics(SM_CXSMICON)); }
		return k * ((big != NULL) + (small != NULL));
	}
	if (SearchPathW(NULL, file, NULL, MAX_PATH, p, &part)) file = p;
	return PrivateExtractIconExW(file, i, big, small, n);
}
EXPORT UINT WINAPI ExtractIconExA(LPCSTR file, int i, HICON *big, HICON *small, UINT n) { AUTOFREE WCHAR *w = file ? wide_of(CP_ACP, file, -1) : NULL; return ExtractIconExW(w, i, big, small, n); }
EXPORT HICON WINAPI ExtractIconW(HINSTANCE m, LPCWSTR file, UINT i)
{
	HICON h = NULL;
	UNUSED(m);
	if (i == 0xffffffff) return (HICON)(ULONG_PTR)ExtractIconExW(file, -1, NULL, NULL, 0);
	return ExtractIconExW(file, (int)i, &h, NULL, 1) >= 1 && h ? h : NULL;
}
EXPORT HICON WINAPI ExtractIconA(HINSTANCE m, LPCSTR file, UINT i) { AUTOFREE WCHAR *w = file ? wide_of(CP_ACP, file, -1) : NULL; return ExtractIconW(m, w, i); }
EXPORT HICON WINAPI ExtractAssociatedIconExW(HINSTANCE m, LPWSTR file, WORD *i, WORD *id) { HICON h; UNUSED(m); if (PrivateExtractIconsW(file, i ? *i : 0, 32, 32, &h, NULL, 1, 0) != 1 || !h) h = icon_for(file, GetFileAttributesW(file), 32, FALSE, FALSE); if (id) *id = 1; return h; }
EXPORT HICON WINAPI ExtractAssociatedIconW(HINSTANCE m, LPWSTR file, WORD *i) { return ExtractAssociatedIconExW(m, file, i, NULL); }
EXPORT HICON WINAPI ExtractAssociatedIconA(HINSTANCE m, LPSTR file, WORD *i) { AUTOFREE WCHAR *w = file ? wide_of(CP_ACP, file, -1) : NULL; return ExtractAssociatedIconW(m, w, i); }
EXPORT HRESULT WINAPI SHDefExtractIconW(LPCWSTR file, int i, UINT f, HICON *big, HICON *small, UINT s)
{
	UNUSED(f);
	if (big) *big = NULL;
	if (small) *small = NULL;
	int q = own_picture(file, i), a = LOWORD(s) ? LOWORD(s) : GetSystemMetrics(SM_CXICON), b = HIWORD(s) ? HIWORD(s) : GetSystemMetrics(SM_CXSMICON);
	if (q >= 0) { if (big) *big = paint(q, -1, a); if (small) *small = paint(q, -1, b); return S_OK; }
	if (big) PrivateExtractIconsW(file, i, a, a, big, NULL, 1, 0);
	if (small) PrivateExtractIconsW(file, i, b, b, small, NULL, 1, 0);
	return (big && *big) || (small && *small) ? S_OK : S_FALSE;
}
EXPORT HRESULT WINAPI SHDefExtractIconA(LPCSTR file, int i, UINT f, HICON *big, HICON *small, UINT s) { AUTOFREE WCHAR *w = wide_of(CP_ACP, file, -1); return SHDefExtractIconW(w, i, f, big, small, s); }
EXPORT HRESULT WINAPI SHGetStockIconInfo(SHSTOCKICONID id, UINT f, SHSTOCKICONINFO *o)
{
	if (!o || o->cbSize != sizeof *o || (unsigned)id >= SIID_MAX_ICONS) return E_INVALIDARG;
	int k = id == SIID_FOLDER || id == SIID_FOLDERFRONT || id == SIID_FOLDERBACK ? P_FOLDER : id == SIID_FOLDEROPEN ? P_OPEN : id == SIID_APPLICATION ? P_PROGRAM : id == SIID_DOCASSOC ? P_TEXT : id == SIID_DRIVEFIXED || id == SIID_DRIVEREMOVE || id == SIID_DRIVE35 || id == SIID_DRIVE525 || id == SIID_DRIVERAM || id == SIID_DRIVEUNKNOWN ? P_DISK :
		id == SIID_DRIVENET || id == SIID_DRIVENETDISABLED || id == SIID_WORLD || id == SIID_MYNETWORK || id == SIID_INTERNET || id == SIID_NETWORKCONNECT ? P_NET : id == SIID_DRIVECD ? P_CD : id == SIID_SERVER || id == SIID_DESKTOPPC || id == SIID_MOBILEPC ? P_COMPUTER : id == SIID_PRINTER ? P_PRINTER : id == SIID_FIND ? P_SEARCH : id == SIID_HELP ? P_HELP :
		id == SIID_SHARE ? P_SHARE : id == SIID_LINK ? P_LINK : id == SIID_RECYCLER ? P_BIN : id == SIID_RECYCLERFULL ? P_BINFULL : id == SIID_LOCK ? P_LOCK : id == SIID_ZIPFILE ? P_ARCHIVE : id == SIID_IMAGEFILES ? P_PICTURE : id == SIID_AUDIOFILES || id == SIID_VIDEOFILES ? P_SOUND : id >= SIID_MEDIACDAUDIO && id <= SIID_MEDIABLANKCD ? P_CD : P_FILE;
	LPCWSTR sys_id = id == SIID_WARNING ? MAKEINTRESOURCEW(32515) : id == SIID_INFO ? MAKEINTRESOURCEW(32516) : id == SIID_ERROR ? MAKEINTRESOURCEW(32513) : id == SIID_SHIELD ? MAKEINTRESOURCEW(32518) : NULL;
	int s = GetSystemMetrics(f & SHGSI_SMALLICON ? SM_CXSMICON : SM_CXICON);
	o->hIcon = NULL;
	o->iSysImageIndex = -1;
	o->iIcon = -(int)id - 1;
	GetSystemDirectoryW(o->szPath, MAX_PATH);
	wcscat(o->szPath, L"\\imageres.dll");
	if (f & SHGSI_ICON) o->hIcon = sys_id ? LoadImageW(NULL, sys_id, IMAGE_ICON, s, s, 0) : paint(k, f & SHGSI_LINKOVERLAY ? P_LINK : -1, s);
	return f & SHGSI_ICON && !o->hIcon ? E_FAIL : S_OK;
}
EXPORT HICON WINAPI DuplicateIcon(HINSTANCE m, HICON h) { UNUSED(m); return CopyIcon(h); }
