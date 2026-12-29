/* SPDX-License-Identifier: EUPL-1.2 */
/* profile.c: .ini files and atoms */
#include "k32.h"

/* ---- .ini files --------------------------------------------------------------------------- */

struct ini { WCHAR *text; SIZE_T n; BYTE wide; WCHAR path[MAX_PATH * 2]; };

/* a name without a directory lies in the Windows directory */
static void ini_path(const WCHAR *file, WCHAR *out)
{
	if (wcschr(file, '\\') || wcschr(file, '/') || (file[0] && file[1] == ':')) { GetFullPathNameW(file, MAX_PATH * 2, out, NULL); return; }
	GetWindowsDirectoryW(out, MAX_PATH);
	wcscat(out, L"\\");
	wcscat(out, file);
}

static BOOL ini_load(struct ini *f, const WCHAR *file)
{
	DWORD n, got = 0;
	memset(f, 0, sizeof *f);
	ini_path(file ? file : L"win.ini", f->path);
	HANDLE h = CreateFileW(f->path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
	if (h == INVALID_HANDLE_VALUE) { f->text = mem_get(2); return FALSE; }
	n = GetFileSize(h, NULL);
	BYTE *b = mem_get(n + 2);
	ReadFile(h, b, n, &got, NULL);
	CloseHandle(h);
	if (got >= 2 && b[0] == 0xff && b[1] == 0xfe) {
		f->wide = 1;
		f->n = got / 2 - 1;
		f->text = mem_get((f->n + 1) * 2);
		memcpy(f->text, b + 2, f->n * 2);
	} else {
		const char *s = (char *)b;
		if (got >= 3 && b[0] == 0xef && b[1] == 0xbb && b[2] == 0xbf) { s += 3; got -= 3; f->wide = 2; }
		f->n = RtxToWide(f->wide ? 65001 : 0, s, got, NULL, 0, NULL);
		f->text = mem_get((f->n + 1) * 2);
		RtxToWide(f->wide ? 65001 : 0, s, got, f->text, f->n, NULL);
	}
	mem_put(b);
	return TRUE;
}

/* one line [a, e) without the blanks around it; returns the start of the next, NULL at the end */
static const WCHAR *line(const WCHAR *p, const WCHAR *end, const WCHAR **a, const WCHAR **e)
{
	if (p >= end) return NULL;
	const WCHAR *q = p;
	while (q < end && *q != '\n' && *q != '\r') q++;
	const WCHAR *next = q;
	if (next < end && *next == '\r') next++;
	if (next < end && *next == '\n') next++;
	while (p < q && (*p == ' ' || *p == '\t')) p++;
	while (q > p && (q[-1] == ' ' || q[-1] == '\t')) q--;
	*a = p; *e = q;
	return next;
}

static BOOL is_section(const WCHAR *a, const WCHAR *e, const WCHAR *name)
{
	if (a >= e || *a != '[') return FALSE;
	a++;
	while (e > a && *e != ']') e--;
	SIZE_T n = e - a;
	return !name || (wcslen(name) == n && !_wcsnicmp(a, name, n));
}
static const WCHAR *key_end(const WCHAR *a, const WCHAR *e, const WCHAR **value)
{
	const WCHAR *q = a;
	while (q < e && *q != '=') q++;
	*value = q < e ? q + 1 : e;
	while (*value < e && (**value == ' ' || **value == '\t')) (*value)++;
	while (q > a && (q[-1] == ' ' || q[-1] == '\t')) q--;
	return q;
}

/* a list of strings into out; what does not fit is cut, and the result is max - 2 */
struct list { WCHAR *out; DWORD max, n; BOOL full; };
static void put(struct list *l, const WCHAR *a, SIZE_T n)
{
	if (l->full) return;
	for (SIZE_T i = 0; i <= n; i++) {
		if (l->n + 2 > l->max) { l->full = TRUE; break; }
		l->out[l->n++] = i < n ? a[i] : 0;
	}
}
static DWORD put_end(struct list *l)
{
	if (l->max < 2) { if (l->max) l->out[0] = 0; return 0; }
	if (l->full) { l->out[l->max - 2] = l->out[l->max - 1] = 0; return l->max - 2; }
	if (!l->n) l->out[0] = 0;
	l->out[l->n] = 0;
	return l->n;
}

EXPORT DWORD WINAPI GetPrivateProfileSectionNamesW(LPWSTR out, DWORD max, LPCWSTR file)
{
	struct ini f;
	struct list l = { out, max, 0, FALSE };
	const WCHAR *a, *e;
	ini_load(&f, file);
	for (const WCHAR *p = f.text, *end = p + f.n; (p = line(p, end, &a, &e)); ) if (is_section(a, e, NULL)) { while (e > a && *e != ']') e--; put(&l, a + 1, e - a - 1); }
	mem_put(f.text);
	return put_end(&l);
}

/* the keys of a section (keys TRUE), or its whole lines */
static DWORD section(const WCHAR *app, WCHAR *out, DWORD max, const WCHAR *file, BOOL keys)
{
	struct ini f;
	struct list l = { out, max, 0, FALSE };
	const WCHAR *a, *e, *v;
	BOOL in = FALSE;
	ini_load(&f, file);
	for (const WCHAR *p = f.text, *end = p + f.n; (p = line(p, end, &a, &e)); ) {
		if (is_section(a, e, NULL)) { if (in) break; in = is_section(a, e, app); continue; }
		if (!in || a == e || *a == ';') continue;
		if (keys) { const WCHAR *k = key_end(a, e, &v); put(&l, a, k - a); }
		else put(&l, a, e - a);
	}
	mem_put(f.text);
	return put_end(&l);
}
EXPORT DWORD WINAPI GetPrivateProfileSectionW(LPCWSTR app, LPWSTR out, DWORD max, LPCWSTR file) { return section(app, out, max, file, FALSE); }

EXPORT DWORD WINAPI GetPrivateProfileStringW(LPCWSTR app, LPCWSTR key, LPCWSTR def, LPWSTR out, DWORD max, LPCWSTR file)
{
	struct ini f;
	const WCHAR *a, *e, *v;
	if (!max) return 0;
	if (!app) return GetPrivateProfileSectionNamesW(out, max, file);
	if (!key) return section(app, out, max, file, TRUE);
	if (!def) def = L"";
	SIZE_T n = wcslen(def), kn = wcslen(key);
	while (n && def[n - 1] == ' ') n--;
	const WCHAR *r = def;
	BOOL in = FALSE;
	ini_load(&f, file);
	for (const WCHAR *p = f.text, *end = p + f.n; (p = line(p, end, &a, &e)); ) {
		if (is_section(a, e, NULL)) { if (in) break; in = is_section(a, e, app); continue; }
		if (!in || a == e || *a == ';') continue;
		const WCHAR *k = key_end(a, e, &v);
		if ((SIZE_T)(k - a) != kn || _wcsnicmp(a, key, kn) || v == e + 1) continue;
		if (e - v >= 2 && (*v == '"' || *v == '\'') && e[-1] == *v) { v++; e--; }
		r = v;
		n = e - v;
		break;
	}
	BOOL cut = n > max - 1;
	if (cut) n = max - 1;
	memcpy(out, r, n * 2);
	out[n] = 0;
	mem_put(f.text);
	set_error(cut ? ERROR_MORE_DATA : 0);
	return n;
}

EXPORT UINT WINAPI GetPrivateProfileIntW(LPCWSTR app, LPCWSTR key, INT def, LPCWSTR file)
{
	WCHAR b[40], *s = b;
	if (!GetPrivateProfileStringW(app, key, L"", b, COUNT(b), file)) return def;
	BOOL neg = *s == '-';
	if (neg || *s == '+') s++;
	UINT v = 0, base = 10;
	if (s[0] == '0' && (s[1] | 32) == 'x') { base = 16; s += 2; }
	for (; *s; s++) {
		UINT d = *s >= '0' && *s <= '9' ? *s - '0' : (*s | 32) >= 'a' && (*s | 32) <= 'f' ? (*s | 32) - 'a' + 10 : 99;
		if (d >= base) break;
		v = v * base + d;
	}
	return neg ? -v : v;
}

static BOOL ini_save(const struct ini *f, const WCHAR *a, SIZE_T na, const WCHAR *b, SIZE_T nb, const WCHAR *c, SIZE_T nc)
{
	HANDLE h = CreateFileW(f->path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL);
	DWORD w;
	if (h == INVALID_HANDLE_VALUE) return FALSE;
	SIZE_T n = na + nb + nc;
	WCHAR *t = mem_get((n + 1) * 2);
	memcpy(t, a, na * 2);
	memcpy(t + na, b, nb * 2);
	memcpy(t + na + nb, c, nc * 2);
	BOOL ok;
	if (f->wide == 1) { WriteFile(h, "\xff\xfe", 2, &w, NULL); ok = WriteFile(h, t, n * 2, &w, NULL); }
	else {
		SIZE_T k = RtxFromWide(f->wide ? 65001 : 0, t, n, NULL, 0, NULL, FALSE, NULL);
		char *m = mem_get(k + 1);
		RtxFromWide(f->wide ? 65001 : 0, t, n, m, k, NULL, FALSE, NULL);
		if (f->wide) WriteFile(h, "\xef\xbb\xbf", 3, &w, NULL);
		ok = WriteFile(h, m, k, &w, NULL);
		mem_put(m);
	}
	mem_put(t);
	CloseHandle(h);
	return ok;
}

/* value NULL removes the key, key NULL removes the section */
EXPORT WINBOOL WINAPI WritePrivateProfileStringW(LPCWSTR app, LPCWSTR key, LPCWSTR value, LPCWSTR file)
{
	struct ini f;
	const WCHAR *a, *e, *v;
	if (!app) return !key && !value ? TRUE : fail(ERROR_FILE_NOT_FOUND);
	ini_load(&f, file);
	const WCHAR *end = f.text + f.n, *from = NULL, *to = NULL, *last = NULL, *sec = NULL;
	BOOL in = FALSE;
	for (const WCHAR *p = f.text, *next; (next = line(p, end, &a, &e)); p = next) {
		if (is_section(a, e, NULL)) {
			if (in) { if (!key) to = p; break; }
			in = is_section(a, e, app);
			if (in) { sec = p; last = next; if (!key) { from = p; to = end; } }
			continue;
		}
		if (!in || a == e) continue;
		last = next;
		if (!key || *a == ';') continue;
		const WCHAR *k = key_end(a, e, &v);
		if ((SIZE_T)(k - a) == wcslen(key) && !_wcsnicmp(a, key, k - a)) { from = p; to = next; break; }
	}
	SIZE_T n = key && value ? wcslen(app) + wcslen(key) + wcslen(value) + 16 : 1;
	WCHAR *t = mem_get(n * 2);
	if (key && value) {
		if (!from) {                    /* new key: at the end of its section, or in a new one */
			if (!sec) { from = to = end; if (f.n && end[-1] != '\n') wcscpy(t, L"\r\n"); wcscat(t, L"["); wcscat(t, app); wcscat(t, L"]\r\n"); }
			else { from = to = last; if (last > f.text && last[-1] != '\n' && last[-1] != '\r') wcscpy(t, L"\r\n"); }
		}
		wcscat(t, key); wcscat(t, L"="); wcscat(t, value); wcscat(t, L"\r\n");
	}
	BOOL ok = TRUE;
	if (from) ok = ini_save(&f, f.text, from - f.text, t, wcslen(t), to, end - to);
	mem_put(t);
	mem_put(f.text);
	return ok;
}

EXPORT WINBOOL WINAPI WritePrivateProfileSectionW(LPCWSTR app, LPCWSTR lines, LPCWSTR file)
{
	WritePrivateProfileStringW(app, NULL, NULL, file);
	for (const WCHAR *p = lines; p && *p; p += wcslen(p) + 1) {
		const WCHAR *eq = wcschr(p, '=');
		if (!eq) continue;
		WCHAR *k = mem_get((eq - p + 1) * 2);
		memcpy(k, p, (eq - p) * 2);
		BOOL ok = WritePrivateProfileStringW(app, k, eq + 1, file);
		mem_put(k);
		if (!ok) return FALSE;
	}
	return TRUE;
}

/* a list of strings or one string, back to ANSI */
static DWORD list_ansi(const WCHAR *w, DWORD n, char *out, DWORD max, BOOL list)
{
	DWORD k = RtxFromWide(0, w, n, NULL, 0, NULL, FALSE, NULL), room = max - (list ? 2 : 1);
	if (k > room) k = RtxFromWide(0, w, n, out, room, NULL, FALSE, NULL), k = room;
	else RtxFromWide(0, w, n, out, k, NULL, FALSE, NULL);
	out[k] = 0;
	if (list) out[k + 1] = 0;
	return k;
}
EXPORT DWORD WINAPI GetPrivateProfileStringA(LPCSTR app, LPCSTR key, LPCSTR def, LPSTR out, DWORD max, LPCSTR file)
{
	WTMP(a, app); WTMP(k, key); WTMP(d, def); WTMP(f, file);
	if (!max) return 0;
	WCHAR *w = mem_get((SIZE_T)max * 2);
	DWORD n = GetPrivateProfileStringW(a.s, k.s, d.s, w, max, f.s);
	n = list_ansi(w, n, out, max, !app || !key);
	mem_put(w);
	return n;
}
/* a structure as hexadecimal digits, and after it the low byte of the sum of its bytes */
static int hex_of(WCHAR c) { return c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1; }
EXPORT WINBOOL WINAPI GetPrivateProfileStructW(LPCWSTR app, LPCWSTR key, LPVOID out, UINT n, LPCWSTR file)
{
	if (!app || !key || !out || n > 0x1000000) return fail(ERROR_BAD_LENGTH);
	DWORD max = n * 2 + 5;
	WCHAR *w = mem_get((SIZE_T)max * 2);
	if (!w) return fail(ERROR_NOT_ENOUGH_MEMORY);
	BOOL ok = GetPrivateProfileStringW(app, key, L"", w, max, file) == n * 2 + 2;
	BYTE sum = 0;
	for (UINT pass = 0; pass < 2 && ok; pass++) for (UINT i = 0; i <= n && ok; i++) {
		int a = hex_of(w[2 * i]), b = hex_of(w[2 * i + 1]);
		BYTE v = (BYTE)(a << 4 | b);
		if (a < 0 || b < 0) ok = FALSE;
		else if (pass) { if (i < n) ((BYTE *)out)[i] = v; }
		else if (i < n) sum += v;
		else ok = sum == v;
	}
	mem_put(w);
	return ok ? TRUE : fail(ERROR_INVALID_DATA);
}
EXPORT WINBOOL WINAPI WritePrivateProfileStructW(LPCWSTR app, LPCWSTR key, LPVOID p, UINT n, LPCWSTR file)
{
	if (!p) return WritePrivateProfileStringW(app, key, NULL, file);
	WCHAR *w = n > 0x1000000 ? NULL : mem_get(((SIZE_T)n * 2 + 3) * 2);
	if (!w) return fail(ERROR_NOT_ENOUGH_MEMORY);
	BYTE sum = 0;
	for (UINT i = 0; i <= n; i++) {
		BYTE v = i < n ? ((BYTE *)p)[i] : sum;
		w[2 * i] = L"0123456789ABCDEF"[v >> 4];
		w[2 * i + 1] = L"0123456789ABCDEF"[v & 15];
		sum += v;
	}
	w[2 * n + 2] = 0;
	BOOL ok = WritePrivateProfileStringW(app, key, w, file);
	mem_put(w);
	return ok;
}
EXPORT WINBOOL WINAPI GetPrivateProfileStructA(LPCSTR app, LPCSTR key, LPVOID out, UINT n, LPCSTR file) { WTMP(a, app); WTMP(k, key); WTMP(f, file); return GetPrivateProfileStructW(a.s, k.s, out, n, f.s); }
EXPORT WINBOOL WINAPI WritePrivateProfileStructA(LPCSTR app, LPCSTR key, LPVOID p, UINT n, LPCSTR file) { WTMP(a, app); WTMP(k, key); WTMP(f, file); return WritePrivateProfileStructW(a.s, k.s, p, n, f.s); }
EXPORT DWORD WINAPI GetPrivateProfileSectionA(LPCSTR app, LPSTR out, DWORD max, LPCSTR file) { WTMP(a, app); WTMP(f, file); if (max < 2) return 0; WCHAR *w = mem_get((SIZE_T)max * 2); DWORD n = GetPrivateProfileSectionW(a.s, w, max, f.s); n = list_ansi(w, n, out, max, TRUE); mem_put(w); return n; }
EXPORT DWORD WINAPI GetPrivateProfileSectionNamesA(LPSTR out, DWORD max, LPCSTR file) { WTMP(f, file); if (max < 2) return 0; WCHAR *w = mem_get((SIZE_T)max * 2); DWORD n = GetPrivateProfileSectionNamesW(w, max, f.s); n = list_ansi(w, n, out, max, TRUE); mem_put(w); return n; }
EXPORT UINT WINAPI GetPrivateProfileIntA(LPCSTR app, LPCSTR key, INT def, LPCSTR file) { WTMP(a, app); WTMP(k, key); WTMP(f, file); return GetPrivateProfileIntW(a.s, k.s, def, f.s); }
EXPORT WINBOOL WINAPI WritePrivateProfileStringA(LPCSTR app, LPCSTR key, LPCSTR value, LPCSTR file) { WTMP(a, app); WTMP(k, key); WTMP(v, value); WTMP(f, file); return WritePrivateProfileStringW(a.s, k.s, v.s, f.s); }
EXPORT DWORD WINAPI GetProfileStringW(LPCWSTR a, LPCWSTR k, LPCWSTR d, LPWSTR out, DWORD max) { return GetPrivateProfileStringW(a, k, d, out, max, L"win.ini"); }
EXPORT DWORD WINAPI GetProfileStringA(LPCSTR a, LPCSTR k, LPCSTR d, LPSTR out, DWORD max) { return GetPrivateProfileStringA(a, k, d, out, max, "win.ini"); }
EXPORT UINT WINAPI GetProfileIntW(LPCWSTR a, LPCWSTR k, INT d) { return GetPrivateProfileIntW(a, k, d, L"win.ini"); }
EXPORT UINT WINAPI GetProfileIntA(LPCSTR a, LPCSTR k, INT d) { return GetPrivateProfileIntA(a, k, d, "win.ini"); }
EXPORT WINBOOL WINAPI WriteProfileStringW(LPCWSTR a, LPCWSTR k, LPCWSTR v) { return WritePrivateProfileStringW(a, k, v, L"win.ini"); }
EXPORT WINBOOL WINAPI WriteProfileStringA(LPCSTR a, LPCSTR k, LPCSTR v) { return WritePrivateProfileStringA(a, k, v, "win.ini"); }

/* ---- atoms: numbers for strings --------------------------------------------------------------------- */

/* The global table is shared by the processes of a user: a named section with a small open hash table, so that DDE,
 * clipboard format names and window messages registered by name agree between programs. The local one is the same thing
 * in private memory. */
#define ATOMS 1021
#define ATOM_BYTES 0x40000
struct atoms { volatile LONG lock, used, tail; struct { LONG at; LONG refs; } slot[ATOMS]; WCHAR text[]; };

static struct atoms *local_table, *global_table;

static struct atoms *table(struct atoms **which, BOOL shared)
{
	struct atoms *t = *which;
	if (t) return t;
	if (shared) {
		HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, ATOM_BYTES, L"RanixAtoms");
		t = h ? MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, 0) : NULL;  /* the handle stays: it keeps the table alive */
	}
	if (!t) t = VirtualAlloc(NULL, ATOM_BYTES, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
	if (!t) return NULL;
	if (InterlockedCompareExchangePointer((void **)which, t, NULL)) { if (shared) UnmapViewOfFile(t); else VirtualFree(t, 0, MEM_RELEASE); }
	return *which;
}

static void atoms_lock(struct atoms *t) { for (int i = 0; InterlockedExchange(&t->lock, 1); i++) if (i > 100) Sleep(0); else YieldProcessor(); }
static void atoms_unlock(struct atoms *t) { InterlockedExchange(&t->lock, 0); }

/* "#123" and small numbers are atoms by themselves */
static BOOL number(const WCHAR *s, ATOM *a)
{
	ULONG v = 0;
	if ((ULONG_PTR)s < 0x10000) { *a = (ATOM)(ULONG_PTR)s; return TRUE; }
	if (*s++ != '#' || !*s) return FALSE;
	for (; *s; s++) { if (*s < '0' || *s > '9') return FALSE; v = v * 10 + *s - '0'; if (v > 0xffff) return FALSE; }
	*a = v;
	return TRUE;
}

enum { ATOM_ADD, ATOM_FIND };
static ATOM atom(struct atoms *t, const WCHAR *s, int op)
{
	ATOM a;
	ULONG h = 0, i, k, n = 0;
	if (number(s, &a)) { if (!a || a >= 0xc000) { set_error(ERROR_INVALID_PARAMETER); return 0; } return a; }
	if (!t) { set_error(ERROR_NOT_ENOUGH_MEMORY); return 0; }
	for (; s[n]; n++) h = h * 31 + RtlUpcaseUnicodeChar(s[n]);
	if (!n || n > 255) { set_error(ERROR_INVALID_PARAMETER); return 0; }
	a = 0;
	atoms_lock(t);
	for (i = h % ATOMS, k = 0; k < ATOMS && t->slot[i].at; k++, i = (i + 1) % ATOMS)
		if (!_wcsicmp(t->text + t->slot[i].at - 1, s)) { a = t->slot[i].refs > 0 || op == ATOM_ADD ? 0xc000 + i : 0; break; }
	if (op == ATOM_ADD) {
		if (a) t->slot[i].refs++;
		else if (k < ATOMS && (t->tail + n + 1) * 2 < ATOM_BYTES - sizeof *t) {
			wcscpy(t->text + t->tail, s);
			t->slot[i].refs = 1;
			t->slot[i].at = t->tail + 1;
			t->tail += n + 1;
			a = 0xc000 + i;
		}
	}
	atoms_unlock(t);
	if (!a) set_error(op == ATOM_ADD ? ERROR_NOT_ENOUGH_MEMORY : ERROR_FILE_NOT_FOUND);
	return a;
}
/* the text stays in the table: names come back again and again, and an atom keeps its number */
static ATOM atom_drop(struct atoms *t, ATOM a)
{
	if (a < 0xc000) return 0;
	ULONG i = a - 0xc000;
	if (!t || i >= ATOMS || !t->slot[i].at || t->slot[i].refs <= 0) { set_error(ERROR_INVALID_HANDLE); return a; }
	atoms_lock(t);
	t->slot[i].refs--;
	atoms_unlock(t);
	return 0;
}
static UINT atom_name(struct atoms *t, ATOM a, WCHAR *out, int max)
{
	WCHAR b[8];
	const WCHAR *s = NULL;
	if (max <= 0) { set_error(ERROR_MORE_DATA); return 0; }
	if (a && a < 0xc000) { char c[8]; int n = _snprintf(c, 8, "#%u", a); for (int i = 0; i <= n; i++) b[i] = c[i]; s = b; }
	else if (a && t && a - 0xc000u < ATOMS && t->slot[a - 0xc000].at && t->slot[a - 0xc000].refs > 0) s = t->text + t->slot[a - 0xc000].at - 1;
	if (!s) { set_error(ERROR_INVALID_HANDLE); return 0; }
	int n = 0;
	for (; s[n] && n < max - 1; n++) out[n] = s[n];
	out[n] = 0;
	return n;
}
#define LOCAL table(&local_table, FALSE)
#define GLOBAL table(&global_table, TRUE)
#define SHORT_NAME(s) ((ULONG_PTR)(s) < 0x10000)

EXPORT ATOM WINAPI AddAtomW(LPCWSTR s) { return atom(LOCAL, s, ATOM_ADD); }
EXPORT ATOM WINAPI FindAtomW(LPCWSTR s) { return atom(LOCAL, s, ATOM_FIND); }
EXPORT ATOM WINAPI DeleteAtom(ATOM a) { return atom_drop(LOCAL, a); }
EXPORT UINT WINAPI GetAtomNameW(ATOM a, LPWSTR out, int max) { return atom_name(LOCAL, a, out, max); }
EXPORT ATOM WINAPI GlobalAddAtomW(LPCWSTR s) { return atom(GLOBAL, s, ATOM_ADD); }
EXPORT ATOM WINAPI GlobalAddAtomExW(LPCWSTR s, DWORD f) { (void)f; return GlobalAddAtomW(s); }
EXPORT ATOM WINAPI GlobalFindAtomW(LPCWSTR s) { return atom(GLOBAL, s, ATOM_FIND); }
EXPORT ATOM WINAPI GlobalDeleteAtom(ATOM a) { return atom_drop(GLOBAL, a); }
EXPORT UINT WINAPI GlobalGetAtomNameW(ATOM a, LPWSTR out, int max) { return atom_name(GLOBAL, a, out, max); }
#define ANSI_IN(name, wide) EXPORT ATOM WINAPI name(LPCSTR s) { if (SHORT_NAME(s)) return wide((LPCWSTR)s); WTMP(w, s); return wide(w.s); }
ANSI_IN(AddAtomA, AddAtomW)
ANSI_IN(FindAtomA, FindAtomW)
ANSI_IN(GlobalAddAtomA, GlobalAddAtomW)
ANSI_IN(GlobalFindAtomA, GlobalFindAtomW)
EXPORT ATOM WINAPI GlobalAddAtomExA(LPCSTR s, DWORD f) { (void)f; return GlobalAddAtomA(s); }
EXPORT UINT WINAPI GetAtomNameA(ATOM a, LPSTR out, int max) { WCHAR w[256]; UINT n = GetAtomNameW(a, w, 256); return n ? list_ansi(w, n, out, max, FALSE) : 0; }
EXPORT UINT WINAPI GlobalGetAtomNameA(ATOM a, LPSTR out, int max) { WCHAR w[256]; UINT n = GlobalGetAtomNameW(a, w, 256); return n ? list_ansi(w, n, out, max, FALSE) : 0; }
EXPORT WINBOOL WINAPI InitAtomTable(DWORD n) { (void)n; return TRUE; }
