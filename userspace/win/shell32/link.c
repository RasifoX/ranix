/* SPDX-License-Identifier: EUPL-1.2 */
/* link.c: .lnk files, read and written as Microsoft's open specification MS-SHLLINK describes them */
#include "shell.h"

struct link {
	IShellLinkW w; IShellLinkA a; IPersistFile f; IPropertyStore *props; LONG refs;
	WCHAR path[MAX_PATH], descr[1024], dir[MAX_PATH], args[1024], icon[MAX_PATH], file[MAX_PATH];
	int icon_at, show;
	WORD hotkey;
	DWORD flags;
	BOOL dirty;
};
#define LW(t) ((struct link *)(t))
#define LA(t) ((struct link *)((char *)(t) - offsetof(struct link, a)))
#define LF(t) ((struct link *)((char *)(t) - offsetof(struct link, f)))

static HRESULT WINAPI lw_query(IShellLinkW *t, REFIID i, void **o)
{
	struct link *l = LW(t);
	if (!o) return E_POINTER;
	*o = NULL;
	if (SAME(i, &IID_IShellLinkA)) return got(o, &l->a);
	if (SAME(i, &IID_IPersistFile) || SAME(i, &IID_IPersist)) return got(o, &l->f);
	if (SAME(i, &IID_IPropertyStore)) { if (!l->props) { HRESULT r = store_new(i, (void **)&l->props); if (FAILED(r)) return r; } return got(o, l->props); }
	return SAME(i, &IID_IUnknown) || SAME(i, &IID_IShellLinkW) ? got(o, t) : E_NOINTERFACE;
}
static ULONG WINAPI lw_add(IShellLinkW *t) { return (ULONG)InterlockedIncrement(&LW(t)->refs); }
static ULONG WINAPI lw_release(IShellLinkW *t) { LONG n = InterlockedDecrement(&LW(t)->refs); if (!n) { if (LW(t)->props) IPropertyStore_Release(LW(t)->props); mem_put(t); } return (ULONG)n; }
static HRESULT WINAPI lw_getpath(IShellLinkW *t, LPWSTR b, int n, WIN32_FIND_DATAW *d, DWORD f)
{
	const struct link *l = LW(t);
	UNUSED(f);
	if (b && n > 0) wcs_copy(b, l->path, (SIZE_T)n);
	if (d) { memset(d, 0, sizeof *d); HANDLE h = *l->path ? FindFirstFileW(l->path, d) : INVALID_HANDLE_VALUE; if (h != INVALID_HANDLE_VALUE) FindClose(h); }
	return *l->path ? S_OK : S_FALSE;
}
static HRESULT WINAPI lw_getlist(IShellLinkW *t, LPITEMIDLIST *o) { *o = NULL; if (!*LW(t)->path) return S_FALSE; *o = idl_of(LW(t)->path); return *o ? S_OK : E_OUTOFMEMORY; }
static HRESULT WINAPI lw_setlist(IShellLinkW *t, LPCITEMIDLIST p) { LW(t)->dirty = TRUE; return idl_path(p, LW(t)->path, MAX_PATH) ? S_OK : E_INVALIDARG; }
#define TEXT_PROP(name, field) \
	static HRESULT WINAPI lw_get##name(IShellLinkW *t, LPWSTR b, int n) { if (n > 0) wcs_copy(b, LW(t)->field, (SIZE_T)n); return S_OK; } \
	static HRESULT WINAPI lw_set##name(IShellLinkW *t, LPCWSTR s) { wcs_copy(LW(t)->field, s ? s : L"", COUNT(LW(t)->field)); LW(t)->dirty = TRUE; return S_OK; }
TEXT_PROP(descr, descr)
TEXT_PROP(dir, dir)
TEXT_PROP(args, args)
static HRESULT WINAPI lw_gethot(IShellLinkW *t, WORD *k) { *k = LW(t)->hotkey; return S_OK; }
static HRESULT WINAPI lw_sethot(IShellLinkW *t, WORD k) { LW(t)->hotkey = k; LW(t)->dirty = TRUE; return S_OK; }
static HRESULT WINAPI lw_getshow(IShellLinkW *t, int *s) { *s = LW(t)->show; return S_OK; }
static HRESULT WINAPI lw_setshow(IShellLinkW *t, int s) { LW(t)->show = s; LW(t)->dirty = TRUE; return S_OK; }
static HRESULT WINAPI lw_geticon(IShellLinkW *t, LPWSTR b, int n, int *i) { if (n > 0) wcs_copy(b, LW(t)->icon, (SIZE_T)n); *i = LW(t)->icon_at; return S_OK; }
static HRESULT WINAPI lw_seticon(IShellLinkW *t, LPCWSTR s, int i) { wcs_copy(LW(t)->icon, s ? s : L"", MAX_PATH); LW(t)->icon_at = i; LW(t)->dirty = TRUE; return S_OK; }
static HRESULT WINAPI lw_setrel(IShellLinkW *t, LPCWSTR s, DWORD r) { UNUSED(t); UNUSED(s); UNUSED(r); return S_OK; }
static HRESULT WINAPI lw_resolve(IShellLinkW *t, HWND w, DWORD f) { UNUSED(w); UNUSED(f); return GetFileAttributesW(LW(t)->path) != INVALID_FILE_ATTRIBUTES ? S_OK : S_FALSE; }
static HRESULT WINAPI lw_setpath(IShellLinkW *t, LPCWSTR s)
{
	struct link *l = LW(t);
	WCHAR x[1024], *part;
	if (!s) return E_INVALIDARG;
	wcs_copy(x, s, COUNT(x));
	SIZE_T n = wcslen(x);
	if (*x == '"' && n > 1) { memmove(x, x + 1, n * 2); if (n > 1 && x[n - 2] == '"') x[n - 2] = 0; }
	if (wcschr(x, '%')) { WCHAR y[1024]; DWORD k = ExpandEnvironmentStringsW(x, y, COUNT(y)); if (k && k <= COUNT(y)) wcscpy(x, y); }
	l->dirty = TRUE;
	if (!wcschr(x, '\\') && !wcschr(x, '/') && SearchPathW(NULL, x, NULL, MAX_PATH, l->path, &part)) return S_OK;
	if (!*x) { *l->path = 0; return S_OK; }
	return GetFullPathNameW(x, MAX_PATH, l->path, NULL) ? S_OK : E_INVALIDARG;
}
static IShellLinkWVtbl lw_table = { lw_query, lw_add, lw_release, lw_getpath, lw_getlist, lw_setlist, lw_getdescr, lw_setdescr, lw_getdir, lw_setdir, lw_getargs, lw_setargs, lw_gethot, lw_sethot, lw_getshow, lw_setshow, lw_geticon, lw_seticon, lw_setrel, lw_resolve, lw_setpath };

/* the same with 8-bit text */
#define W(t) (&LA(t)->w)
static HRESULT WINAPI la_query(IShellLinkA *t, REFIID i, void **o) { return lw_query(W(t), i, o); }
static ULONG WINAPI la_add(IShellLinkA *t) { return lw_add(W(t)); }
static ULONG WINAPI la_release(IShellLinkA *t) { return lw_release(W(t)); }
static HRESULT WINAPI la_getpath(IShellLinkA *t, LPSTR b, int n, WIN32_FIND_DATAA *d, DWORD f)
{
	UNUSED(f);
	if (b && n > 0) to_ansi(LA(t)->path, b, n);
	if (d) { memset(d, 0, sizeof *d); char p[MAX_PATH]; to_ansi(LA(t)->path, p, MAX_PATH); HANDLE h = *p ? FindFirstFileA(p, d) : INVALID_HANDLE_VALUE; if (h != INVALID_HANDLE_VALUE) FindClose(h); }
	return *LA(t)->path ? S_OK : S_FALSE;
}
static HRESULT WINAPI la_getlist(IShellLinkA *t, LPITEMIDLIST *o) { return lw_getlist(W(t), o); }
static HRESULT WINAPI la_setlist(IShellLinkA *t, LPCITEMIDLIST p) { return lw_setlist(W(t), p); }
#define TEXT_PROPA(name, field) \
	static HRESULT WINAPI la_get##name(IShellLinkA *t, LPSTR b, int n) { if (n > 0) to_ansi(LA(t)->field, b, n); return S_OK; } \
	static HRESULT WINAPI la_set##name(IShellLinkA *t, LPCSTR s) { AUTOFREE WCHAR *w = s ? wide_of(CP_ACP, s, -1) : NULL; return lw_set##name(W(t), w); }
TEXT_PROPA(descr, descr)
TEXT_PROPA(dir, dir)
TEXT_PROPA(args, args)
static HRESULT WINAPI la_gethot(IShellLinkA *t, WORD *k) { return lw_gethot(W(t), k); }
static HRESULT WINAPI la_sethot(IShellLinkA *t, WORD k) { return lw_sethot(W(t), k); }
static HRESULT WINAPI la_getshow(IShellLinkA *t, int *s) { return lw_getshow(W(t), s); }
static HRESULT WINAPI la_setshow(IShellLinkA *t, int s) { return lw_setshow(W(t), s); }
static HRESULT WINAPI la_geticon(IShellLinkA *t, LPSTR b, int n, int *i) { if (n > 0) to_ansi(LA(t)->icon, b, n); *i = LA(t)->icon_at; return S_OK; }
static HRESULT WINAPI la_seticon(IShellLinkA *t, LPCSTR s, int i) { AUTOFREE WCHAR *w = s ? wide_of(CP_ACP, s, -1) : NULL; return lw_seticon(W(t), w, i); }
static HRESULT WINAPI la_setrel(IShellLinkA *t, LPCSTR s, DWORD r) { UNUSED(t); UNUSED(s); UNUSED(r); return S_OK; }
static HRESULT WINAPI la_resolve(IShellLinkA *t, HWND w, DWORD f) { return lw_resolve(W(t), w, f); }
static HRESULT WINAPI la_setpath(IShellLinkA *t, LPCSTR s) { AUTOFREE WCHAR *w = s ? wide_of(CP_ACP, s, -1) : NULL; return lw_setpath(W(t), w); }
static IShellLinkAVtbl la_table = { la_query, la_add, la_release, la_getpath, la_getlist, la_setlist, la_getdescr, la_setdescr, la_getdir, la_setdir, la_getargs, la_setargs, la_gethot, la_sethot, la_getshow, la_setshow, la_geticon, la_seticon, la_setrel, la_resolve, la_setpath };

/* ---- the file -------------------------------------------------------------------------------------------------------------------------------- */

#pragma pack(push, 1)
struct head { DWORD size; GUID id; DWORD flags, attr; FILETIME made, used, changed; DWORD bytes; int icon, show; WORD hotkey, r1; DWORD r2, r3; };
#pragma pack(pop)
static const GUID link_id = { 0x21401, 0, 0, { 0xc0, 0, 0, 0, 0, 0, 0, 0x46 } };
enum { HAS_LIST = 1, HAS_INFO = 2, HAS_NAME = 4, HAS_REL = 8, HAS_DIR = 0x10, HAS_ARGS = 0x20, HAS_ICON = 0x40, IS_WIDE = 0x80 };

static HRESULT WINAPI lf_query(IPersistFile *t, REFIID i, void **o) { return lw_query(&LF(t)->w, i, o); }
static ULONG WINAPI lf_add(IPersistFile *t) { return lw_add(&LF(t)->w); }
static ULONG WINAPI lf_release(IPersistFile *t) { return lw_release(&LF(t)->w); }
static HRESULT WINAPI lf_class(IPersistFile *t, CLSID *c) { UNUSED(t); *c = link_id; return S_OK; }
static HRESULT WINAPI lf_dirty(IPersistFile *t) { return LF(t)->dirty ? S_OK : S_FALSE; }
static BOOL text_at(const BYTE *b, DWORD n, DWORD at, BOOL wide, WCHAR *out)
{
	if (at >= n) return FALSE;
	if (wide) { DWORD i = 0; for (; at + 2 * i + 1 < n && i < MAX_PATH - 1; i++) { memcpy(&out[i], b + at + 2 * i, 2); if (!out[i]) return i > 0; } out[i] = 0; return i > 0; }
	DWORD l = 0;
	while (at + l < n && b[at + l]) l++;
	int k = MultiByteToWideChar(CP_ACP, 0, (const char *)b + at, (int)min(l, MAX_PATH - 1), out, MAX_PATH - 1);
	out[k] = 0;
	return k > 0;
}
static DWORD d32(const BYTE *b) { DWORD v; memcpy(&v, b, 4); return v; }
static HRESULT parse(struct link *l, const BYTE *b, DWORD n)
{
	struct head h;
	DWORD at = sizeof h;
	if (n < sizeof h) return E_FAIL;
	memcpy(&h, b, sizeof h);
	if (h.size != 0x4c || !SAME(&h.id, &link_id)) return E_FAIL;
	l->icon_at = h.icon;
	l->show = h.show ? h.show : SW_SHOWNORMAL;
	l->hotkey = h.hotkey;
	l->flags = h.flags;
	*l->path = *l->descr = *l->dir = *l->args = *l->icon = 0;
	if (h.flags & HAS_LIST) {
		if (at + 2 > n) return E_FAIL;
		WORD k;
		memcpy(&k, b + at, 2);
		at += 2;
		if (at + k > n) return E_FAIL;
		if (k > 8 && b[at + 2] == 'R' && b[at + 3] == 'X') idl_path((LPCITEMIDLIST)(b + at), l->path, MAX_PATH);
		at += k;
	}
	if (h.flags & HAS_INFO) {
		if (at + 0x1c > n) return E_FAIL;
		const BYTE *i = b + at;
		DWORD size = d32(i), head = d32(i + 4), fl = d32(i + 8);
		if (size < 0x1c || size > n - at) return E_FAIL;
		WCHAR base[MAX_PATH] = { 0 }, tail[MAX_PATH] = { 0 };
		if (fl & 1) {
			if (!(head >= 0x24 && text_at(i, size, d32(i + 0x1c), TRUE, base))) text_at(i, size, d32(i + 16), FALSE, base);
			if (!(head >= 0x24 && text_at(i, size, d32(i + 0x20), TRUE, tail))) text_at(i, size, d32(i + 24), FALSE, tail);
			if (wcslen(base) + wcslen(tail) < MAX_PATH && *base) { wcscpy(l->path, base); wcscat(l->path, tail); }
		}
		at += size;
	}
	struct { DWORD f; WCHAR *o; SIZE_T n; } s[] = { { HAS_NAME, l->descr, COUNT(l->descr) }, { HAS_REL, NULL, 0 }, { HAS_DIR, l->dir, COUNT(l->dir) }, { HAS_ARGS, l->args, COUNT(l->args) }, { HAS_ICON, l->icon, COUNT(l->icon) } };
	for (int i = 0; i < COUNT(s); i++) {
		WORD k;
		if (!(h.flags & s[i].f)) continue;
		if (at + 2 > n) return E_FAIL;
		memcpy(&k, b + at, 2);
		at += 2;
		DWORD bytes = h.flags & IS_WIDE ? k * 2u : k;
		if (at + bytes > n) return E_FAIL;
		if (s[i].o) { AUTOFREE WCHAR *t = h.flags & IS_WIDE ? mem_get(bytes + 2) : wide_of(CP_ACP, (const char *)b + at, k); if (t) { if (h.flags & IS_WIDE) memcpy(t, b + at, bytes); wcs_copy(s[i].o, t, s[i].n); } }
		at += bytes;
	}
	return S_OK;
}
static HRESULT WINAPI lf_load(IPersistFile *t, LPCOLESTR p, DWORD m)
{
	struct link *l = LF(t);
	UNUSED(m);
	HANDLE h = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
	if (h == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
	DWORD n = GetFileSize(h, NULL), k;
	AUTOFREE BYTE *b = n < 1 << 20 ? mem_raw(n + 1) : NULL;
	HRESULT r = b && ReadFile(h, b, n, &k, NULL) && k == n ? parse(l, b, n) : E_FAIL;
	CloseHandle(h);
	if (SUCCEEDED(r)) { wcs_copy(l->file, p, MAX_PATH); l->dirty = FALSE; }
	return r;
}
static BYTE *put(BYTE *o, const void *p, SIZE_T n) { memcpy(o, p, n); return o + n; }
static BYTE *put_text(BYTE *o, const WCHAR *s) { WORD n = (WORD)wcslen(s); return put(put(o, &n, 2), s, n * 2u); }
static HRESULT WINAPI lf_save(IPersistFile *t, LPCOLESTR p, BOOL remember)
{
	struct link *l = LF(t);
	WIN32_FILE_ATTRIBUTE_DATA a = { 0 };
	struct head h = { .size = 0x4c, .id = link_id, .flags = IS_WIDE, .icon = l->icon_at, .show = l->show, .hotkey = l->hotkey };
	AUTOFREE BYTE *b = mem_get(16384);
	BYTE *o = b;
	if (!b) return E_OUTOFMEMORY;
	if (!p) p = l->file;
	if (!*p) return E_INVALIDARG;
	if (*l->path && GetFileAttributesExW(l->path, GetFileExInfoStandard, &a)) { h.attr = a.dwFileAttributes; h.made = a.ftCreationTime; h.used = a.ftLastAccessTime; h.changed = a.ftLastWriteTime; h.bytes = a.nFileSizeLow; }
	if (*l->path) h.flags |= HAS_INFO;
	if (*l->descr) h.flags |= HAS_NAME;
	if (*l->dir) h.flags |= HAS_DIR;
	if (*l->args) h.flags |= HAS_ARGS;
	if (*l->icon) h.flags |= HAS_ICON;
	o = put(o, &h, sizeof h);
	if (*l->path) {
		/* where it is: volume (none known) and the whole path, in both kinds of text */
		AUTOFREE char *s = ansi_of(CP_ACP, l->path, -1);
		DWORD sl = s ? (DWORD)strlen(s) + 1 : 1, wl = ((DWORD)wcslen(l->path) + 1) * 2, vol = 0x11, base = 0x24 + vol, tail = base + sl, wbase = tail + 1, wtail = wbase + wl;
		DWORD i[9] = { wtail + 2, 0x24, 1, 0x24, base, 0, tail, wbase, wtail }, v[4] = { vol, DRIVE_FIXED, 0, 0x10 };
		o = put(o, i, sizeof i);
		o = put(put(o, v, sizeof v), "", 1);
		o = put(o, s ? s : "", sl);
		o = put(o, "", 1);
		o = put(o, l->path, wl);
		o = put(o, L"", 2);
	}
	if (*l->descr) o = put_text(o, l->descr);
	if (*l->dir) o = put_text(o, l->dir);
	if (*l->args) o = put_text(o, l->args);
	if (*l->icon) o = put_text(o, l->icon);
	o = put(o, "\0\0\0", 4);
	HANDLE f = CreateFileW(p, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
	DWORD k;
	BOOL ok = WriteFile(f, b, (DWORD)(o - b), &k, NULL);
	HRESULT r = ok ? S_OK : HRESULT_FROM_WIN32(GetLastError());
	CloseHandle(f);
	if (SUCCEEDED(r) && remember) { if (p != l->file) wcs_copy(l->file, p, MAX_PATH); l->dirty = FALSE; }
	return r;
}
static HRESULT WINAPI lf_saved(IPersistFile *t, LPCOLESTR p) { UNUSED(t); UNUSED(p); return S_OK; }
static HRESULT WINAPI lf_file(IPersistFile *t, LPOLESTR *o) { *o = NULL; const WCHAR *s = *LF(t)->file ? LF(t)->file : L"*.lnk"; *o = CoTaskMemAlloc((wcslen(s) + 1) * 2); if (!*o) return E_OUTOFMEMORY; wcscpy(*o, s); return *LF(t)->file ? S_OK : S_FALSE; }
static IPersistFileVtbl lf_table = { lf_query, lf_add, lf_release, lf_class, lf_dirty, lf_load, lf_save, lf_saved, lf_file };

HRESULT link_new(REFIID i, void **o)
{
	struct link *l = mem_get(sizeof *l);
	*o = NULL;
	if (!l) return E_OUTOFMEMORY;
	l->w.lpVtbl = &lw_table;
	l->a.lpVtbl = &la_table;
	l->f.lpVtbl = &lf_table;
	l->refs = 1;
	l->show = SW_SHOWNORMAL;
	HRESULT r = lw_query(&l->w, i, o);
	lw_release(&l->w);
	return r;
}
