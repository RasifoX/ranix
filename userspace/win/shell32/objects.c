/* SPDX-License-Identifier: EUPL-1.2 */
/* objects.c: the shell's COM classes: items (files), links, the task bar, known folders */
#include "shell.h"

#define ADDREF(T, S) static ULONG WINAPI T##_add(void *t) { return (ULONG)InterlockedIncrement(&((S *)t)->refs); }
static HRESULT text_out(LPWSTR *o, const WCHAR *s) { if (!o) return E_INVALIDARG; *o = CoTaskMemAlloc((wcslen(s) + 1) * 2); if (!*o) return E_OUTOFMEMORY; wcscpy(*o, s); return S_OK; }
static const WCHAR *leaf(const WCHAR *p) { const WCHAR *a = wcsrchr(p, '\\'); return a && a[1] ? a + 1 : p; }

/* ---- a store of properties ------------------------------------------------------------------------------------------------------------- */

struct store { IPropertyStore i; LONG refs; int n; struct { PROPERTYKEY k; PROPVARIANT v; } p[32]; };
static HRESULT WINAPI ps_query(IPropertyStore *t, REFIID i, void **o) { *o = NULL; return SAME(i, &IID_IUnknown) || SAME(i, &IID_IPropertyStore) ? got(o, t) : E_NOINTERFACE; }
static ULONG WINAPI ps_add(IPropertyStore *t) { return (ULONG)InterlockedIncrement(&((struct store *)t)->refs); }
static ULONG WINAPI ps_release(IPropertyStore *t) { struct store *s = (struct store *)t; LONG n = InterlockedDecrement(&s->refs); if (!n) { for (int i = 0; i < s->n; i++) PropVariantClear(&s->p[i].v); mem_put(s); } return (ULONG)n; }
static HRESULT WINAPI ps_count(IPropertyStore *t, DWORD *n) { if (!n) return E_POINTER; *n = (DWORD)((struct store *)t)->n; return S_OK; }
static HRESULT WINAPI ps_at(IPropertyStore *t, DWORD i, PROPERTYKEY *k) { struct store *s = (struct store *)t; if (i >= (DWORD)s->n) return E_INVALIDARG; *k = s->p[i].k; return S_OK; }
static int ps_find(struct store *s, REFPROPERTYKEY k) { for (int i = 0; i < s->n; i++) if (!memcmp(&s->p[i].k, k, sizeof *k)) return i; return -1; }
static HRESULT WINAPI ps_get(IPropertyStore *t, REFPROPERTYKEY k, PROPVARIANT *v) { struct store *s = (struct store *)t; int i = ps_find(s, k); PropVariantInit(v); return i < 0 ? S_OK : PropVariantCopy(v, &s->p[i].v); }
static HRESULT WINAPI ps_set(IPropertyStore *t, REFPROPERTYKEY k, REFPROPVARIANT v) { struct store *s = (struct store *)t; int i = ps_find(s, k); if (i < 0) { if (s->n == COUNT(s->p)) return E_OUTOFMEMORY; i = s->n++; s->p[i].k = *k; } else PropVariantClear(&s->p[i].v); return PropVariantCopy(&s->p[i].v, v); }
static HRESULT WINAPI ps_commit(IPropertyStore *t) { UNUSED(t); return S_OK; }
static IPropertyStoreVtbl ps_table = { ps_query, ps_add, ps_release, ps_count, ps_at, ps_get, ps_set, ps_commit };
HRESULT store_new(REFIID i, void **o) { struct store *s = mem_get(sizeof *s); *o = NULL; if (!s) return E_OUTOFMEMORY; s->i.lpVtbl = &ps_table; s->refs = 1; HRESULT r = ps_query(&s->i, i, o); ps_release(&s->i); return r; }
/* a window's own: the task bar reads the application's name from it. It lives as long as the window's property. */
EXPORT HRESULT WINAPI SHGetPropertyStoreForWindow(HWND w, REFIID i, void **o)
{
	if (!o) return E_INVALIDARG;
	*o = NULL;
	if (!IsWindow(w)) return HRESULT_FROM_WIN32(ERROR_INVALID_WINDOW_HANDLE);
	IPropertyStore *s = GetPropW(w, L"RxShellProperties");
	if (!s) { HRESULT r = store_new(&IID_IPropertyStore, (void **)&s); if (FAILED(r)) return r; if (!SetPropW(w, L"RxShellProperties", s)) { IPropertyStore_Release(s); return E_FAIL; } }
	return ps_query(s, i, o);
}
EXPORT HRESULT WINAPI SHGetPropertyStoreFromParsingName(PCWSTR p, IBindCtx *b, GETPROPERTYSTOREFLAGS f, REFIID i, void **o) { UNUSED(p); UNUSED(b); UNUSED(f); return store_new(i, o); }

/* ---- a file or a folder as an object -------------------------------------------------------------------------------------------------------- */

struct item { IShellItem2 i; IPersistIDList p; LONG refs; WCHAR path[MAX_PATH]; };
#define ITEM(t) ((struct item *)(t))
#define ITEMP(t) ((struct item *)((char *)(t) - offsetof(struct item, p)))
static HRESULT WINAPI it_query(IShellItem2 *t, REFIID i, void **o) { if (!o) return E_POINTER; *o = NULL; if (SAME(i, &IID_IPersistIDList) || SAME(i, &IID_IPersist)) return got(o, &ITEM(t)->p); return SAME(i, &IID_IUnknown) || SAME(i, &IID_IShellItem) || SAME(i, &IID_IShellItem2) ? got(o, t) : E_NOINTERFACE; }
static ULONG WINAPI it_add(IShellItem2 *t) { return (ULONG)InterlockedIncrement(&ITEM(t)->refs); }
static ULONG WINAPI it_release(IShellItem2 *t) { LONG n = InterlockedDecrement(&ITEM(t)->refs); if (!n) mem_put(t); return (ULONG)n; }
static HRESULT folder_new(const WCHAR *path, REFIID, void **);
static HRESULT items_new(const WCHAR *dir, REFIID, void **);
static HRESULT WINAPI it_bind(IShellItem2 *t, IBindCtx *b, REFGUID h, REFIID i, void **o)
{
	static const GUID folder = { 0x3981e224, 0xf559, 0x11d3, { 0x8e, 0x3a, 0x00, 0xc0, 0x4f, 0x68, 0x37, 0xd5 } }, items = { 0x94f60519, 0x2850, 0x4924, { 0xaa, 0x5a, 0xd1, 0x5e, 0x84, 0x86, 0x80, 0x39 } }, stream = { 0x1cebb3ab, 0x7c10, 0x499a, { 0xa4, 0x17, 0x92, 0xca, 0x16, 0xc4, 0xcb, 0x83 } };
	UNUSED(b);
	if (!o) return E_POINTER;
	*o = NULL;
	if (SAME(h, &folder)) return folder_new(ITEM(t)->path, i, o);
	if (SAME(h, &items)) return items_new(ITEM(t)->path, i, o);
	if (SAME(h, &stream)) { HRESULT (WINAPI *open)(LPCWSTR, DWORD, DWORD, BOOL, IStream *, IStream **); HMODULE m = LoadLibraryW(L"shlwapi.dll"); if (m && (*(FARPROC *)&open = GetProcAddress(m, "SHCreateStreamOnFileEx"))) return open(ITEM(t)->path, STGM_READ, 0, FALSE, NULL, (IStream **)o); }
	return E_NOTIMPL;
}
static HRESULT WINAPI it_parent(IShellItem2 *t, IShellItem **o)
{
	WCHAR p[MAX_PATH];
	if (!o) return E_POINTER;
	*o = NULL;
	wcscpy(p, ITEM(t)->path);
	WCHAR *k = wcsrchr(p, '\\');
	if (!k || !k[1]) return E_FAIL;
	k[k - p == 2] = 0;
	return item_new(p, &IID_IShellItem, (void **)o);
}
static HRESULT name_of(const WCHAR *p, SIGDN s, LPWSTR *o)
{
	WCHAR u[MAX_PATH + 16];
	if (s == SIGDN_URL) { wfmt(u, COUNT(u), L"file:///%s", p); for (WCHAR *k = u; *k; k++) if (*k == '\\') *k = '/'; return text_out(o, u); }
	return text_out(o, s == SIGDN_FILESYSPATH || s == SIGDN_DESKTOPABSOLUTEPARSING || s == SIGDN_DESKTOPABSOLUTEEDITING ? p : leaf(p));
}
static HRESULT WINAPI it_name(IShellItem2 *t, SIGDN s, LPWSTR *o) { return name_of(ITEM(t)->path, s, o); }
static SFGAOF attributes(const WCHAR *p)
{
	DWORD a = GetFileAttributesW(p);
	SFGAOF s = SFGAO_FILESYSTEM | SFGAO_CANCOPY | SFGAO_CANMOVE | SFGAO_CANLINK | SFGAO_CANRENAME | SFGAO_CANDELETE;
	if (a == INVALID_FILE_ATTRIBUTES) return SFGAO_FILESYSTEM;
	return s | (a & FILE_ATTRIBUTE_DIRECTORY ? SFGAO_FOLDER | SFGAO_FILESYSANCESTOR | SFGAO_HASSUBFOLDER | SFGAO_STORAGE : SFGAO_STREAM) | (a & FILE_ATTRIBUTE_READONLY ? SFGAO_READONLY : 0) | (a & FILE_ATTRIBUTE_HIDDEN ? SFGAO_HIDDEN : 0);
}
static HRESULT WINAPI it_attr(IShellItem2 *t, SFGAOF m, SFGAOF *o) { if (!o) return E_POINTER; *o = attributes(ITEM(t)->path) & m; return *o == m ? S_OK : S_FALSE; }
static HRESULT WINAPI it_compare(IShellItem2 *t, IShellItem *x, SICHINTF h, int *r) { LPWSTR p; UNUSED(h); if (!x || !r) return E_POINTER; HRESULT e = IShellItem_GetDisplayName(x, SIGDN_FILESYSPATH, &p); if (FAILED(e)) return e; *r = _wcsicmp(ITEM(t)->path, p); CoTaskMemFree(p); return *r ? S_FALSE : S_OK; }
static HRESULT WINAPI it_store(IShellItem2 *t, GETPROPERTYSTOREFLAGS f, REFIID i, void **o) { UNUSED(t); UNUSED(f); return store_new(i, o); }
static HRESULT WINAPI it_store2(IShellItem2 *t, GETPROPERTYSTOREFLAGS f, IUnknown *c, REFIID i, void **o) { UNUSED(c); return it_store(t, f, i, o); }
static HRESULT WINAPI it_store3(IShellItem2 *t, const PROPERTYKEY *k, UINT n, GETPROPERTYSTOREFLAGS f, REFIID i, void **o) { UNUSED(k); UNUSED(n); return it_store(t, f, i, o); }
static HRESULT WINAPI it_descr(IShellItem2 *t, REFPROPERTYKEY k, REFIID i, void **o) { UNUSED(t); UNUSED(k); UNUSED(i); *o = NULL; return E_NOTIMPL; }
static HRESULT WINAPI it_update(IShellItem2 *t, IBindCtx *b) { UNUSED(t); UNUSED(b); return S_OK; }
#define NOPROP HRESULT_FROM_WIN32(ERROR_NOT_FOUND)
static HRESULT WINAPI it_prop(IShellItem2 *t, REFPROPERTYKEY k, PROPVARIANT *v) { UNUSED(t); UNUSED(k); PropVariantInit(v); return NOPROP; }
static HRESULT WINAPI it_clsid(IShellItem2 *t, REFPROPERTYKEY k, CLSID *v) { UNUSED(t); UNUSED(k); UNUSED(v); return NOPROP; }
static HRESULT WINAPI it_time(IShellItem2 *t, REFPROPERTYKEY k, FILETIME *v) { WIN32_FILE_ATTRIBUTE_DATA a; if (!GetFileAttributesExW(ITEM(t)->path, GetFileExInfoStandard, &a)) return NOPROP; *v = k->pid == 15 ? a.ftCreationTime : k->pid == 16 ? a.ftLastAccessTime : a.ftLastWriteTime; return S_OK; }
static HRESULT WINAPI it_int(IShellItem2 *t, REFPROPERTYKEY k, int *v) { UNUSED(t); UNUSED(k); UNUSED(v); return NOPROP; }
static HRESULT WINAPI it_text(IShellItem2 *t, REFPROPERTYKEY k, LPWSTR *v) { UNUSED(t); UNUSED(k); *v = NULL; return NOPROP; }
static HRESULT WINAPI it_u32(IShellItem2 *t, REFPROPERTYKEY k, ULONG *v) { UNUSED(t); UNUSED(k); UNUSED(v); return NOPROP; }
static HRESULT WINAPI it_u64(IShellItem2 *t, REFPROPERTYKEY k, ULONGLONG *v) { WIN32_FILE_ATTRIBUTE_DATA a; if (k->pid != 12 || !GetFileAttributesExW(ITEM(t)->path, GetFileExInfoStandard, &a)) return NOPROP; *v = (ULONGLONG)a.nFileSizeHigh << 32 | a.nFileSizeLow; return S_OK; }
static HRESULT WINAPI it_bool(IShellItem2 *t, REFPROPERTYKEY k, WINBOOL *v) { UNUSED(t); UNUSED(k); UNUSED(v); return NOPROP; }
static IShellItem2Vtbl it_table = { it_query, it_add, it_release, it_bind, it_parent, it_name, it_attr, it_compare, it_store, it_store2, it_store3, it_descr, it_update, it_prop, it_clsid, it_time, it_int, it_text, it_u32, it_u64, it_bool };
static HRESULT WINAPI ip_query(IPersistIDList *t, REFIID i, void **o) { return it_query(&ITEMP(t)->i, i, o); }
static ULONG WINAPI ip_add(IPersistIDList *t) { return it_add(&ITEMP(t)->i); }
static ULONG WINAPI ip_release(IPersistIDList *t) { return it_release(&ITEMP(t)->i); }
static HRESULT WINAPI ip_class(IPersistIDList *t, CLSID *c) { static const GUID id = { 0x9ac9fbe1, 0xe0a2, 0x4ad6, { 0xb4, 0xee, 0xe2, 0x12, 0x01, 0x3e, 0xa9, 0x17 } }; UNUSED(t); *c = id; return S_OK; }
static HRESULT WINAPI ip_set(IPersistIDList *t, LPCITEMIDLIST l) { return idl_path(l, ITEMP(t)->path, MAX_PATH) ? S_OK : E_INVALIDARG; }
static HRESULT WINAPI ip_get(IPersistIDList *t, LPITEMIDLIST *l) { *l = idl_of(ITEMP(t)->path); return *l ? S_OK : E_OUTOFMEMORY; }
static IPersistIDListVtbl ip_table = { ip_query, ip_add, ip_release, ip_class, ip_set, ip_get };
HRESULT item_new(const WCHAR *path, REFIID i, void **o)
{
	struct item *t = mem_get(sizeof *t);
	*o = NULL;
	if (!t) return E_OUTOFMEMORY;
	t->i.lpVtbl = &it_table;
	t->p.lpVtbl = &ip_table;
	t->refs = 1;
	wcs_copy(t->path, path, MAX_PATH);
	SIZE_T n = wcslen(t->path);
	if (n > 3 && t->path[n - 1] == '\\') t->path[n - 1] = 0;
	HRESULT r = it_query(&t->i, i, o);
	it_release(&t->i);
	return r;
}
EXPORT HRESULT WINAPI SHCreateItemFromParsingName(PCWSTR p, IBindCtx *b, REFIID i, void **o)
{
	WCHAR f[MAX_PATH];
	UNUSED(b);
	if (!o) return E_INVALIDARG;
	*o = NULL;
	if (!p || !*p || !GetFullPathNameW(p, MAX_PATH, f, NULL)) return E_INVALIDARG;
	if (GetFileAttributesW(f) == INVALID_FILE_ATTRIBUTES) return HRESULT_FROM_WIN32(GetLastError());
	return item_new(f, i, o);
}
EXPORT HRESULT WINAPI SHCreateItemFromIDList(LPCITEMIDLIST l, REFIID i, void **o) { WCHAR p[MAX_PATH]; if (!o) return E_INVALIDARG; *o = NULL; return idl_path(l, p, MAX_PATH) ? item_new(p, i, o) : E_INVALIDARG; }
EXPORT HRESULT WINAPI SHCreateShellItem(LPCITEMIDLIST up, IShellFolder *f, LPCITEMIDLIST l, IShellItem **o) { UNUSED(f); LPITEMIDLIST c = ILCombine(up, l); HRESULT r = SHCreateItemFromIDList(c, &IID_IShellItem, (void **)o); CoTaskMemFree(c); return r; }
EXPORT HRESULT WINAPI SHCreateItemFromRelativeName(IShellItem *up, PCWSTR n, IBindCtx *b, REFIID i, void **o) { LPWSTR p; WCHAR t[MAX_PATH * 2]; if (!o) return E_INVALIDARG; *o = NULL; HRESULT r = IShellItem_GetDisplayName(up, SIGDN_FILESYSPATH, &p); if (FAILED(r)) return r; wfmt(t, COUNT(t), L"%s\\%s", p, n); t[COUNT(t) - 1] = 0; CoTaskMemFree(p); return SHCreateItemFromParsingName(t, b, i, o); }
EXPORT HRESULT WINAPI SHCreateItemInKnownFolder(REFKNOWNFOLDERID g, DWORD f, PCWSTR n, REFIID i, void **o) { PWSTR p; WCHAR t[MAX_PATH * 2]; if (!o) return E_INVALIDARG; *o = NULL; HRESULT r = SHGetKnownFolderPath(g, f, NULL, &p); if (FAILED(r)) return r; wfmt(t, COUNT(t), n ? L"%s\\%s" : L"%s", p, n); t[COUNT(t) - 1] = 0; CoTaskMemFree(p); return SHCreateItemFromParsingName(t, NULL, i, o); }
EXPORT HRESULT WINAPI SHGetIDListFromObject(IUnknown *u, LPITEMIDLIST *l) { IPersistIDList *p; if (!l) return E_INVALIDARG; *l = NULL; if (!u) return E_INVALIDARG; HRESULT r = IUnknown_QueryInterface(u, &IID_IPersistIDList, (void **)&p); if (FAILED(r)) return r; r = p->lpVtbl->GetIDList(p, l); p->lpVtbl->Release(p); return r; }
EXPORT HRESULT WINAPI SHGetItemFromObject(IUnknown *u, REFIID i, void **o) { LPITEMIDLIST l; if (!o) return E_INVALIDARG; *o = NULL; HRESULT r = SHGetIDListFromObject(u, &l); if (FAILED(r)) return r; r = SHCreateItemFromIDList(l, i, o); CoTaskMemFree(l); return r; }

/* ---- several of them: an array, and going through it --------------------------------------------------------------------------------------- */

struct items { IShellItemArray a; IEnumShellItems e; IEnumIDList l; LONG refs; int n, at; SHCONTF want; IShellItem *v[]; };
#define ARR(t) ((struct items *)(t))
#define ARRE(t) ((struct items *)((char *)(t) - offsetof(struct items, e)))
#define ARRL(t) ((struct items *)((char *)(t) - offsetof(struct items, l)))
static HRESULT WINAPI ia_query(IShellItemArray *t, REFIID i, void **o) { if (!o) return E_POINTER; *o = NULL; if (SAME(i, &IID_IEnumShellItems)) return got(o, &ARR(t)->e); if (SAME(i, &IID_IEnumIDList)) return got(o, &ARR(t)->l); return SAME(i, &IID_IUnknown) || SAME(i, &IID_IShellItemArray) ? got(o, t) : E_NOINTERFACE; }
static ULONG WINAPI ia_add(IShellItemArray *t) { return (ULONG)InterlockedIncrement(&ARR(t)->refs); }
static ULONG WINAPI ia_release(IShellItemArray *t) { struct items *s = ARR(t); LONG n = InterlockedDecrement(&s->refs); if (!n) { for (int i = 0; i < s->n; i++) IShellItem_Release(s->v[i]); mem_put(s); } return (ULONG)n; }
static HRESULT WINAPI ia_bind(IShellItemArray *t, IBindCtx *b, REFGUID h, REFIID i, void **o) { UNUSED(t); UNUSED(b); UNUSED(h); UNUSED(i); *o = NULL; return E_NOTIMPL; }
static HRESULT WINAPI ia_store(IShellItemArray *t, GETPROPERTYSTOREFLAGS f, REFIID i, void **o) { UNUSED(t); UNUSED(f); return store_new(i, o); }
static HRESULT WINAPI ia_descr(IShellItemArray *t, REFPROPERTYKEY k, REFIID i, void **o) { UNUSED(t); UNUSED(k); UNUSED(i); *o = NULL; return E_NOTIMPL; }
static HRESULT WINAPI ia_attr(IShellItemArray *t, SIATTRIBFLAGS f, SFGAOF m, SFGAOF *o)
{
	SFGAOF r = (f & 3) == SIATTRIBFLAGS_OR ? 0 : m, a;
	for (int i = 0; i < ARR(t)->n; i++) { a = 0; IShellItem_GetAttributes(ARR(t)->v[i], m, &a); if ((f & 3) == SIATTRIBFLAGS_OR) r |= a; else r &= a; }
	*o = r;
	return r == m ? S_OK : S_FALSE;
}
static HRESULT WINAPI ia_count(IShellItemArray *t, DWORD *n) { *n = (DWORD)ARR(t)->n; return S_OK; }
static HRESULT WINAPI ia_at(IShellItemArray *t, DWORD i, IShellItem **o) { *o = NULL; if (i >= (DWORD)ARR(t)->n) return E_INVALIDARG; return got((void **)o, ARR(t)->v[i]); }
static HRESULT items_of(IShellItem *const *v, int n, struct items **o);
static HRESULT WINAPI ia_enum(IShellItemArray *t, IEnumShellItems **o) { struct items *s; HRESULT r = items_of(ARR(t)->v, ARR(t)->n, &s); *o = SUCCEEDED(r) ? &s->e : NULL; return r; }
static IShellItemArrayVtbl ia_table = { ia_query, ia_add, ia_release, ia_bind, ia_store, ia_descr, ia_attr, ia_count, ia_at, ia_enum };
static HRESULT WINAPI ie_query(IEnumShellItems *t, REFIID i, void **o) { if (SAME(i, &IID_IUnknown)) return got(o, t); return ia_query(&ARRE(t)->a, i, o); }
static ULONG WINAPI ie_add(IEnumShellItems *t) { return ia_add(&ARRE(t)->a); }
static ULONG WINAPI ie_release(IEnumShellItems *t) { return ia_release(&ARRE(t)->a); }
static HRESULT WINAPI ie_next(IEnumShellItems *t, ULONG n, IShellItem **o, ULONG *k) { struct items *s = ARRE(t); ULONG c = 0; for (; c < n && s->at < s->n; c++) got((void **)&o[c], s->v[s->at++]); if (k) *k = c; return c == n ? S_OK : S_FALSE; }
static HRESULT WINAPI ie_skip(IEnumShellItems *t, ULONG n) { struct items *s = ARRE(t); s->at = min(s->at + (int)n, s->n); return S_OK; }
static HRESULT WINAPI ie_reset(IEnumShellItems *t) { ARRE(t)->at = 0; return S_OK; }
static HRESULT WINAPI ie_clone(IEnumShellItems *t, IEnumShellItems **o) { return ia_enum(&ARRE(t)->a, o); }
static IEnumShellItemsVtbl ie_table = { ie_query, ie_add, ie_release, ie_next, ie_skip, ie_reset, ie_clone };
/* the same as item lists with only the last name, for IShellFolder */
static HRESULT WINAPI il_query(IEnumIDList *t, REFIID i, void **o) { if (SAME(i, &IID_IUnknown)) return got(o, t); return ia_query(&ARRL(t)->a, i, o); }
static ULONG WINAPI il_add(IEnumIDList *t) { return ia_add(&ARRL(t)->a); }
static ULONG WINAPI il_release(IEnumIDList *t) { return ia_release(&ARRL(t)->a); }
static HRESULT WINAPI il_next(IEnumIDList *t, ULONG n, LPITEMIDLIST *o, ULONG *k)
{
	struct items *s = ARRL(t);
	ULONG c = 0;
	while (c < n && s->at < s->n) { const struct item *i = ITEM(s->v[s->at++]); if (!(o[c] = idl_of(leaf(i->path)))) return E_OUTOFMEMORY; c++; }
	if (k) *k = c;
	return c == n ? S_OK : S_FALSE;
}
static HRESULT WINAPI il_skip(IEnumIDList *t, ULONG n) { struct items *s = ARRL(t); s->at = min(s->at + (int)n, s->n); return S_OK; }
static HRESULT WINAPI il_reset(IEnumIDList *t) { ARRL(t)->at = 0; return S_OK; }
static HRESULT WINAPI il_clone(IEnumIDList *t, IEnumIDList **o) { struct items *s; HRESULT r = items_of(ARRL(t)->v, ARRL(t)->n, &s); *o = SUCCEEDED(r) ? &s->l : NULL; return r; }
static IEnumIDListVtbl il_table = { il_query, il_add, il_release, il_next, il_skip, il_reset, il_clone };
static HRESULT items_of(IShellItem *const *v, int n, struct items **o)
{
	struct items *s = mem_get(sizeof *s + (SIZE_T)n * sizeof *v);
	*o = s;
	if (!s) return E_OUTOFMEMORY;
	s->a.lpVtbl = &ia_table; s->e.lpVtbl = &ie_table; s->l.lpVtbl = &il_table;
	s->refs = 1;
	for (int i = 0; i < n; i++) got((void **)&s->v[i], v[i]);
	s->n = n;
	return S_OK;
}
static HRESULT list_dir(const WCHAR *dir, SHCONTF f, struct items **o)
{
	WCHAR p[MAX_PATH * 2];
	WIN32_FIND_DATAW d;
	IShellItem **v = NULL;
	int n = 0;
	*o = NULL;
	wfmt(p, COUNT(p), dir[wcslen(dir) - 1] == '\\' ? L"%s*" : L"%s\\*", dir);
	HANDLE h = FindFirstFileW(p, &d);
	if (h != INVALID_HANDLE_VALUE) {
		do {
			BOOL sub = (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
			if (!wcscmp(d.cFileName, L".") || !wcscmp(d.cFileName, L"..") || !(f & (sub ? SHCONTF_FOLDERS : SHCONTF_NONFOLDERS)) || (d.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN && !(f & SHCONTF_INCLUDEHIDDEN))) continue;
			if (!(n & 63)) { void *g = mem_grow(v, ((SIZE_T)n + 64) * sizeof *v); if (!g) break; v = g; }
			wfmt(p, COUNT(p), dir[wcslen(dir) - 1] == '\\' ? L"%s%s" : L"%s\\%s", dir, d.cFileName);
			if (SUCCEEDED(item_new(p, &IID_IShellItem, (void **)&v[n]))) n++;
		} while (FindNextFileW(h, &d));
		FindClose(h);
	}
	HRESULT r = items_of(v, n, o);
	for (int i = 0; i < n; i++) IShellItem_Release(v[i]);
	mem_put(v);
	return r;
}
static HRESULT items_new(const WCHAR *dir, REFIID i, void **o) { struct items *s; HRESULT r = list_dir(dir, SHCONTF_FOLDERS | SHCONTF_NONFOLDERS, &s); if (FAILED(r)) return r; r = ia_query(&s->a, i, o); ia_release(&s->a); return r; }
HRESULT items_from(WCHAR *const *paths, int n, REFIID i, void **o)
{
	IShellItem **v = mem_get((SIZE_T)(n + 1) * sizeof *v);
	struct items *s;
	int k = 0;
	*o = NULL;
	if (!v) return E_OUTOFMEMORY;
	for (; k < n; k++) if (FAILED(item_new(paths[k], &IID_IShellItem, (void **)&v[k]))) break;
	HRESULT r = k == n ? items_of(v, n, &s) : E_OUTOFMEMORY;
	while (k--) IShellItem_Release(v[k]);
	mem_put(v);
	if (FAILED(r)) return r;
	r = ia_query(&s->a, i, o);
	ia_release(&s->a);
	return r;
}
/* for comdlg32: files chosen in a dialog, as an array */
EXPORT HRESULT WINAPI ShellRtxItems(WCHAR *const *paths, int n, REFIID i, void **o) { return items_from(paths, n, i, o); }
EXPORT HRESULT WINAPI ShellRtxItem(const WCHAR *path, REFIID i, void **o) { return item_new(path, i, o); }
EXPORT HRESULT WINAPI SHCreateShellItemArrayFromShellItem(IShellItem *t, REFIID i, void **o) { struct items *s; if (!o) return E_INVALIDARG; *o = NULL; HRESULT r = items_of(&t, 1, &s); if (FAILED(r)) return r; r = ia_query(&s->a, i, o); ia_release(&s->a); return r; }
EXPORT HRESULT WINAPI SHCreateShellItemArrayFromIDLists(UINT n, LPCITEMIDLIST *l, IShellItemArray **o)
{
	IShellItem **v = mem_get((n + 1ull) * sizeof *v);
	struct items *s;
	UINT k = 0;
	*o = NULL;
	if (!v) return E_OUTOFMEMORY;
	for (; k < n; k++) if (FAILED(SHCreateItemFromIDList(l[k], &IID_IShellItem, (void **)&v[k]))) break;
	HRESULT r = k == n ? items_of(v, (int)n, &s) : E_INVALIDARG;
	while (k--) IShellItem_Release(v[k]);
	mem_put(v);
	if (SUCCEEDED(r)) *o = &s->a;
	return r;
}
EXPORT HRESULT WINAPI SHCreateShellItemArray(LPCITEMIDLIST up, IShellFolder *f, UINT n, LPCITEMIDLIST *l, IShellItemArray **o)
{
	LPITEMIDLIST *v = mem_get((n + 1ull) * sizeof *v);
	UNUSED(f);
	if (!v) return E_OUTOFMEMORY;
	for (UINT i = 0; i < n; i++) v[i] = ILCombine(up, l[i]);
	HRESULT r = SHCreateShellItemArrayFromIDLists(n, (LPCITEMIDLIST *)v, o);
	for (UINT i = 0; i < n; i++) CoTaskMemFree(v[i]);
	mem_put(v);
	return r;
}
EXPORT HRESULT WINAPI SHCreateShellItemArrayFromDataObject(IDataObject *d, REFIID i, void **o)
{
	FORMATETC f = { CF_HDROP, NULL, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
	STGMEDIUM m;
	*o = NULL;
	HRESULT r = IDataObject_GetData(d, &f, &m);
	if (FAILED(r)) return r;
	UINT n = DragQueryFileW((HDROP)m.hGlobal, 0xffffffff, NULL, 0);
	WCHAR **v = mem_get((n + 1ull) * sizeof *v);
	r = E_OUTOFMEMORY;
	if (v) {
		UINT k = 0;
		for (; k < n; k++) { UINT l = DragQueryFileW((HDROP)m.hGlobal, k, NULL, 0); if (!(v[k] = mem_get((l + 1ull) * 2))) break; DragQueryFileW((HDROP)m.hGlobal, k, v[k], l + 1); }
		if (k == n) r = items_from(v, (int)n, i, o);
		while (k--) mem_put(v[k]);
		mem_put(v);
	}
	ReleaseStgMedium(&m);
	return r;
}

/* ---- a folder as a name space ------------------------------------------------------------------------------------------------------------------ */

struct folder { IShellFolder2 i; IPersistFolder2 p; LONG refs; WCHAR path[MAX_PATH]; };
#define FOL(t) ((struct folder *)(t))
#define FOLP(t) ((struct folder *)((char *)(t) - offsetof(struct folder, p)))
static HRESULT WINAPI fo_query(IShellFolder2 *t, REFIID i, void **o) { if (!o) return E_POINTER; *o = NULL; if (SAME(i, &IID_IPersist) || SAME(i, &IID_IPersistFolder) || SAME(i, &IID_IPersistFolder2)) return got(o, &FOL(t)->p); return SAME(i, &IID_IUnknown) || SAME(i, &IID_IShellFolder) || SAME(i, &IID_IShellFolder2) ? got(o, t) : E_NOINTERFACE; }
static ULONG WINAPI fo_add(IShellFolder2 *t) { return (ULONG)InterlockedIncrement(&FOL(t)->refs); }
static ULONG WINAPI fo_release(IShellFolder2 *t) { LONG n = InterlockedDecrement(&FOL(t)->refs); if (!n) mem_put(t); return (ULONG)n; }
static BOOL fo_path(const struct folder *f, LPCITEMIDLIST l, WCHAR *out)
{
	WCHAR n[MAX_PATH];
	if (!idl_path(l, n, MAX_PATH)) return FALSE;
	if (n[0] && (n[1] == ':' || n[0] == '\\')) { wcscpy(out, n); return TRUE; }
	const WCHAR *d = f->path;
	WCHAR desk[MAX_PATH];
	if (!*d) { if (FAILED(folder_path(CSIDL_DESKTOPDIRECTORY, FALSE, desk))) return FALSE; d = desk; }
	SIZE_T k = wcslen(d);
	if (k + wcslen(n) + 2 > MAX_PATH) return FALSE;
	wcscpy(out, d);
	if (k && out[k - 1] != '\\') out[k++] = '\\';
	wcscpy(out + k, n);
	return TRUE;
}
static HRESULT WINAPI fo_parse(IShellFolder2 *t, HWND w, LPBC b, LPOLESTR s, ULONG *eaten, LPITEMIDLIST *o, ULONG *a)
{
	WCHAR p[MAX_PATH], full[MAX_PATH];
	UNUSED(w); UNUSED(b);
	if (!s || !o) return E_INVALIDARG;
	*o = NULL;
	if (s[0] && (s[1] == ':' || s[0] == '\\' || !*FOL(t)->path)) wcs_copy(p, s, MAX_PATH);
	else { if (wcslen(FOL(t)->path) + wcslen(s) + 2 > MAX_PATH) return HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE); wfmt(p, MAX_PATH, L"%s\\%s", FOL(t)->path, s); }
	if (!GetFullPathNameW(p, MAX_PATH, full, NULL)) return E_INVALIDARG;
	if (GetFileAttributesW(full) == INVALID_FILE_ATTRIBUTES) return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
	if (eaten) *eaten = (ULONG)wcslen(s);
	if (a) *a &= attributes(full);
	*o = idl_of(full);
	return *o ? S_OK : E_OUTOFMEMORY;
}
static HRESULT WINAPI fo_enum(IShellFolder2 *t, HWND w, SHCONTF f, IEnumIDList **o)
{
	struct items *s;
	WCHAR d[MAX_PATH];
	UNUSED(w);
	*o = NULL;
	if (*FOL(t)->path) wcscpy(d, FOL(t)->path); else if (FAILED(folder_path(CSIDL_DESKTOPDIRECTORY, FALSE, d))) return E_FAIL;
	HRESULT r = list_dir(d, f, &s);
	if (SUCCEEDED(r)) *o = &s->l;
	return r;
}
static HRESULT WINAPI fo_bind(IShellFolder2 *t, LPCITEMIDLIST l, LPBC b, REFIID i, void **o) { WCHAR p[MAX_PATH]; UNUSED(b); *o = NULL; return fo_path(FOL(t), l, p) ? folder_new(p, i, o) : E_INVALIDARG; }
static HRESULT WINAPI fo_compare(IShellFolder2 *t, LPARAM lp, LPCITEMIDLIST a, LPCITEMIDLIST b)
{
	WCHAR p[MAX_PATH], q[MAX_PATH];
	UNUSED(lp);
	if (!fo_path(FOL(t), a, p) || !fo_path(FOL(t), b, q)) return E_INVALIDARG;
	int da = (GetFileAttributesW(p) & FILE_ATTRIBUTE_DIRECTORY) != 0, db = (GetFileAttributesW(q) & FILE_ATTRIBUTE_DIRECTORY) != 0, r = da != db ? db - da : _wcsicmp(p, q);
	return MAKE_HRESULT(SEVERITY_SUCCESS, 0, (USHORT)(short)(r < 0 ? -1 : r > 0));
}
static HRESULT WINAPI fo_view(IShellFolder2 *t, HWND w, REFIID i, void **o) { UNUSED(t); UNUSED(w); UNUSED(i); *o = NULL; return E_NOTIMPL; }
static HRESULT WINAPI fo_attr(IShellFolder2 *t, UINT n, LPCITEMIDLIST *l, SFGAOF *a) { WCHAR p[MAX_PATH]; if (!n) *a &= attributes(FOL(t)->path); for (UINT i = 0; i < n; i++) { if (!fo_path(FOL(t), l[i], p)) return E_INVALIDARG; *a &= attributes(p); } return S_OK; }

struct xicon { IExtractIconW i; LONG refs; WCHAR path[MAX_PATH]; };
static HRESULT WINAPI xi_query(IExtractIconW *t, REFIID i, void **o) { *o = NULL; return SAME(i, &IID_IUnknown) || SAME(i, &IID_IExtractIconW) ? got(o, t) : E_NOINTERFACE; }
static ULONG WINAPI xi_add(IExtractIconW *t) { return (ULONG)InterlockedIncrement(&((struct xicon *)t)->refs); }
static ULONG WINAPI xi_release(IExtractIconW *t) { LONG n = InterlockedDecrement(&((struct xicon *)t)->refs); if (!n) mem_put(t); return (ULONG)n; }
static HRESULT WINAPI xi_where(IExtractIconW *t, UINT f, PWSTR b, UINT n, int *i, UINT *o) { WCHAR p[MAX_PATH]; UNUSED(f); icon_files(((struct xicon *)t)->path, p, i); if (o) *o = 0; if (!*p) { *o = GIL_NOTFILENAME; wcs_copy(b, ((struct xicon *)t)->path, n); return S_OK; } wcs_copy(b, p, n); return S_OK; }
static HRESULT WINAPI xi_get(IExtractIconW *t, PCWSTR f, UINT i, HICON *big, HICON *small, UINT s)
{
	SHFILEINFOW a, b;
	UNUSED(f); UNUSED(i); UNUSED(s);
	const WCHAR *p = ((struct xicon *)t)->path;
	if (big) *big = SHGetFileInfoW(p, 0, &a, sizeof a, SHGFI_ICON) ? a.hIcon : NULL;
	if (small) *small = SHGetFileInfoW(p, 0, &b, sizeof b, SHGFI_ICON | SHGFI_SMALLICON) ? b.hIcon : NULL;
	return S_OK;
}
/* mingw's table for C lacks the first three */
static const struct { HRESULT (WINAPI *q)(IExtractIconW *, REFIID, void **); ULONG (WINAPI *a)(IExtractIconW *), (WINAPI *r)(IExtractIconW *); HRESULT (WINAPI *where)(IExtractIconW *, UINT, PWSTR, UINT, int *, UINT *), (WINAPI *get)(IExtractIconW *, PCWSTR, UINT, HICON *, HICON *, UINT); } xi_table = { xi_query, xi_add, xi_release, xi_where, xi_get };
static HRESULT WINAPI fo_ui(IShellFolder2 *t, HWND w, UINT n, LPCITEMIDLIST *l, REFIID i, UINT *res, void **o)
{
	UNUSED(w); UNUSED(res);
	*o = NULL;
	if (!n) return E_INVALIDARG;
	if (SAME(i, &IID_IExtractIconW)) {
		struct xicon *x = mem_get(sizeof *x);
		if (!x) return E_OUTOFMEMORY;
		x->i.lpVtbl = (IExtractIconWVtbl *)&xi_table;
		x->refs = 1;
		if (!fo_path(FOL(t), l[0], x->path)) { mem_put(x); return E_INVALIDARG; }
		*o = x;
		return S_OK;
	}
	if (SAME(i, &IID_IDataObject)) {
		/* the files, as they go over the clipboard */
		SIZE_T k = 1;
		WCHAR p[MAX_PATH];
		for (UINT j = 0; j < n; j++) { if (!fo_path(FOL(t), l[j], p)) return E_INVALIDARG; k += wcslen(p) + 1; }
		HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DROPFILES) + k * 2);
		DROPFILES *d = g ? GlobalLock(g) : NULL;
		if (!d) return E_OUTOFMEMORY;
		d->pFiles = sizeof *d;
		d->fWide = TRUE;
		WCHAR *q = (WCHAR *)(d + 1);
		for (UINT j = 0; j < n; j++) { fo_path(FOL(t), l[j], p); wcscpy(q, p); q += wcslen(p) + 1; }
		GlobalUnlock(g);
		static HRESULT (WINAPI *make)(HGLOBAL, IDataObject **);
		if (!make) *(FARPROC *)&make = GetProcAddress(GetModuleHandleW(L"ole32.dll"), "OleRtxFiles");
		HRESULT r = make ? make(g, (IDataObject **)o) : E_NOTIMPL;
		if (FAILED(r)) GlobalFree(g);
		return r;
	}
	return E_NOINTERFACE;
}
static HRESULT WINAPI fo_name(IShellFolder2 *t, LPCITEMIDLIST l, SHGDNF f, LPSTRRET s) { WCHAR p[MAX_PATH]; if (!fo_path(FOL(t), l, p)) return E_INVALIDARG; s->uType = STRRET_WSTR; return text_out(&s->pOleStr, f & SHGDN_FORPARSING && !(f & SHGDN_INFOLDER) ? p : leaf(p)); }
static HRESULT WINAPI fo_rename(IShellFolder2 *t, HWND w, LPCITEMIDLIST l, LPCOLESTR n, SHGDNF f, LPITEMIDLIST *o)
{
	WCHAR p[MAX_PATH], q[MAX_PATH];
	UNUSED(w); UNUSED(f);
	if (o) *o = NULL;
	if (!fo_path(FOL(t), l, p)) return E_INVALIDARG;
	wcscpy(q, p);
	WCHAR *k = (WCHAR *)leaf(q);
	if (k - q + wcslen(n) + 1 > MAX_PATH) return HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE);
	wcscpy(k, n);
	if (!MoveFileW(p, q)) return HRESULT_FROM_WIN32(GetLastError());
	if (o) *o = idl_of(n);
	return S_OK;
}
static HRESULT WINAPI fo_search(IShellFolder2 *t, GUID *g) { UNUSED(t); UNUSED(g); return E_NOTIMPL; }
static HRESULT WINAPI fo_searches(IShellFolder2 *t, IEnumExtraSearch **o) { UNUSED(t); *o = NULL; return E_NOTIMPL; }
static HRESULT WINAPI fo_column(IShellFolder2 *t, DWORD r, ULONG *s, ULONG *d) { UNUSED(t); UNUSED(r); if (s) *s = 0; if (d) *d = 0; return S_OK; }
static HRESULT WINAPI fo_state(IShellFolder2 *t, UINT c, SHCOLSTATEF *f) { UNUSED(t); if (c > 3) return E_INVALIDARG; *f = SHCOLSTATE_TYPE_STR | SHCOLSTATE_ONBYDEFAULT; return S_OK; }
static HRESULT WINAPI fo_detail(IShellFolder2 *t, LPCITEMIDLIST l, const SHCOLUMNID *c, VARIANT *v) { UNUSED(t); UNUSED(l); UNUSED(c); memset(v, 0, sizeof *v); return E_NOTIMPL; }
static HRESULT WINAPI fo_details(IShellFolder2 *t, LPCITEMIDLIST l, UINT c, SHELLDETAILS *d) { UNUSED(t); UNUSED(l); UNUSED(c); UNUSED(d); return E_NOTIMPL; }
static HRESULT WINAPI fo_map(IShellFolder2 *t, UINT c, SHCOLUMNID *id) { UNUSED(t); UNUSED(c); UNUSED(id); return E_NOTIMPL; }
static IShellFolder2Vtbl fo_table = { fo_query, fo_add, fo_release, fo_parse, fo_enum, fo_bind, fo_bind, fo_compare, fo_view, fo_attr, fo_ui, fo_name, fo_rename, fo_search, fo_searches, fo_column, fo_state, fo_detail, fo_details, fo_map };
static HRESULT WINAPI fp_query(IPersistFolder2 *t, REFIID i, void **o) { return fo_query(&FOLP(t)->i, i, o); }
static ULONG WINAPI fp_add(IPersistFolder2 *t) { return fo_add(&FOLP(t)->i); }
static ULONG WINAPI fp_release(IPersistFolder2 *t) { return fo_release(&FOLP(t)->i); }
static HRESULT WINAPI fp_class(IPersistFolder2 *t, CLSID *c) { static const GUID fs = { 0xf3364ba0, 0x65b9, 0x11ce, { 0xa9, 0xba, 0x00, 0xaa, 0x00, 0x4a, 0xe8, 0x37 } }; UNUSED(t); *c = fs; return S_OK; }
static HRESULT WINAPI fp_init(IPersistFolder2 *t, LPCITEMIDLIST l) { return idl_path(l, FOLP(t)->path, MAX_PATH) ? S_OK : E_INVALIDARG; }
static HRESULT WINAPI fp_cur(IPersistFolder2 *t, LPITEMIDLIST *l) { *l = idl_of(FOLP(t)->path); return *l ? S_OK : E_OUTOFMEMORY; }
static IPersistFolder2Vtbl fp_table = { fp_query, fp_add, fp_release, fp_class, fp_init, fp_cur };
static HRESULT folder_new(const WCHAR *path, REFIID i, void **o)
{
	struct folder *f = mem_get(sizeof *f);
	*o = NULL;
	if (!f) return E_OUTOFMEMORY;
	f->i.lpVtbl = &fo_table;
	f->p.lpVtbl = &fp_table;
	f->refs = 1;
	wcs_copy(f->path, path, MAX_PATH);
	HRESULT r = fo_query(&f->i, i, o);
	fo_release(&f->i);
	return r;
}
HRESULT desktop_new(REFIID i, void **o) { return folder_new(L"", i, o); }
EXPORT HRESULT WINAPI SHGetDesktopFolder(IShellFolder **o) { return desktop_new(&IID_IShellFolder, (void **)o); }
EXPORT HRESULT WINAPI SHBindToObject(IShellFolder *f, LPCITEMIDLIST l, IBindCtx *b, REFIID i, void **o)
{
	IShellFolder *d;
	*o = NULL;
	if (!f) { HRESULT r = SHGetDesktopFolder(&d); if (FAILED(r)) return r; f = d; } else IShellFolder_AddRef(f);
	HRESULT r = l && l->mkid.cb ? IShellFolder_BindToObject(f, l, b, i, o) : IShellFolder_QueryInterface(f, i, o);
	IShellFolder_Release(f);
	return r;
}
EXPORT HRESULT WINAPI SHBindToParent(LPCITEMIDLIST l, REFIID i, void **o, LPCITEMIDLIST *last)
{
	WCHAR p[MAX_PATH];
	*o = NULL;
	if (last) *last = l ? ILFindLastID(l) : NULL;
	if (!idl_path(l, p, MAX_PATH)) return E_INVALIDARG;
	WCHAR *k = wcsrchr(p, '\\');
	if (k) k[k - p == 2] = 0;
	return folder_new(p, i, o);
}
EXPORT HRESULT WINAPI SHBindToFolderIDListParent(IShellFolder *f, LPCITEMIDLIST l, REFIID i, void **o, LPCITEMIDLIST *last) { UNUSED(f); return SHBindToParent(l, i, o, last); }
EXPORT HRESULT WINAPI SHOpenFolderAndSelectItems(LPCITEMIDLIST l, UINT n, LPCITEMIDLIST *v, DWORD f)
{
	WCHAR p[MAX_PATH];
	UNUSED(v); UNUSED(f);
	if (!idl_path(l, p, MAX_PATH)) return E_INVALIDARG;
	if (!n && !(GetFileAttributesW(p) & FILE_ATTRIBUTE_DIRECTORY)) { WCHAR *k = wcsrchr(p, '\\'); if (k) k[k - p == 2] = 0; }
	return (INT_PTR)ShellExecuteW(NULL, L"open", p, NULL, NULL, SW_SHOWNORMAL) > 32 ? S_OK : E_FAIL;
}
EXPORT HRESULT WINAPI SHOpenWithDialog(HWND w, const OPENASINFO *i) { return i && (INT_PTR)ShellExecuteW(w, L"open", i->pcszFile, NULL, NULL, SW_SHOWNORMAL) > 32 ? S_OK : E_FAIL; }

/* ---- the task bar --------------------------------------------------------------------------------------------------------------------------------- */

struct bar { ITaskbarList4 i; LONG refs; };
static HRESULT WINAPI tb_query(ITaskbarList4 *t, REFIID i, void **o) { *o = NULL; return SAME(i, &IID_IUnknown) || SAME(i, &IID_ITaskbarList) || SAME(i, &IID_ITaskbarList2) || SAME(i, &IID_ITaskbarList3) || SAME(i, &IID_ITaskbarList4) ? got(o, t) : E_NOINTERFACE; }
static ULONG WINAPI tb_add(ITaskbarList4 *t) { return (ULONG)InterlockedIncrement(&((struct bar *)t)->refs); }
static ULONG WINAPI tb_release(ITaskbarList4 *t) { LONG n = InterlockedDecrement(&((struct bar *)t)->refs); if (!n) mem_put(t); return (ULONG)n; }
static HRESULT WINAPI tb_init(ITaskbarList4 *t) { UNUSED(t); return S_OK; }
static HRESULT WINAPI tb_win(ITaskbarList4 *t, HWND w) { UNUSED(t); return IsWindow(w) ? S_OK : E_INVALIDARG; }
static HRESULT WINAPI tb_full(ITaskbarList4 *t, HWND w, WINBOOL on) { UNUSED(on); return tb_win(t, w); }
static HRESULT WINAPI tb_value(ITaskbarList4 *t, HWND w, ULONGLONG a, ULONGLONG b) { UNUSED(a); UNUSED(b); return tb_win(t, w); }
static HRESULT WINAPI tb_state(ITaskbarList4 *t, HWND w, TBPFLAG f) { UNUSED(f); return tb_win(t, w); }
static HRESULT WINAPI tb_tab(ITaskbarList4 *t, HWND w, HWND m) { UNUSED(w); UNUSED(m); UNUSED(t); return S_OK; }
static HRESULT WINAPI tb_active(ITaskbarList4 *t, HWND w, HWND m, DWORD r) { UNUSED(t); UNUSED(w); UNUSED(m); UNUSED(r); return S_OK; }
static HRESULT WINAPI tb_buttons(ITaskbarList4 *t, HWND w, UINT n, LPTHUMBBUTTON b) { UNUSED(n); UNUSED(b); return tb_win(t, w); }
static HRESULT WINAPI tb_images(ITaskbarList4 *t, HWND w, HIMAGELIST l) { UNUSED(l); return tb_win(t, w); }
static HRESULT WINAPI tb_overlay(ITaskbarList4 *t, HWND w, HICON i, LPCWSTR s) { UNUSED(i); UNUSED(s); return tb_win(t, w); }
static HRESULT WINAPI tb_tip(ITaskbarList4 *t, HWND w, LPCWSTR s) { UNUSED(s); return tb_win(t, w); }
static HRESULT WINAPI tb_clip(ITaskbarList4 *t, HWND w, RECT *r) { UNUSED(r); return tb_win(t, w); }
static HRESULT WINAPI tb_props(ITaskbarList4 *t, HWND w, STPFLAG f) { UNUSED(f); UNUSED(w); UNUSED(t); return S_OK; }
static ITaskbarList4Vtbl tb_table = { tb_query, tb_add, tb_release, tb_init, tb_win, tb_win, tb_win, tb_win, tb_full, tb_value, tb_state, tb_tab, tb_win, tb_tab, tb_active, tb_buttons, tb_buttons, tb_images, tb_overlay, tb_tip, tb_clip, tb_props };
HRESULT taskbar_new(REFIID i, void **o) { struct bar *b = mem_get(sizeof *b); *o = NULL; if (!b) return E_OUTOFMEMORY; b->i.lpVtbl = &tb_table; b->refs = 1; HRESULT r = tb_query(&b->i, i, o); tb_release(&b->i); return r; }

/* lists of a program's documents at its button: taken, not shown */
struct dest { ICustomDestinationList i; LONG refs; };
static HRESULT WINAPI dl_query(ICustomDestinationList *t, REFIID i, void **o) { *o = NULL; return SAME(i, &IID_IUnknown) || SAME(i, &IID_ICustomDestinationList) ? got(o, t) : E_NOINTERFACE; }
static ULONG WINAPI dl_add(ICustomDestinationList *t) { return (ULONG)InterlockedIncrement(&((struct dest *)t)->refs); }
static ULONG WINAPI dl_release(ICustomDestinationList *t) { LONG n = InterlockedDecrement(&((struct dest *)t)->refs); if (!n) mem_put(t); return (ULONG)n; }
static HRESULT WINAPI dl_id(ICustomDestinationList *t, LPCWSTR s) { UNUSED(t); UNUSED(s); return S_OK; }
static HRESULT WINAPI dl_begin(ICustomDestinationList *t, UINT *n, REFIID i, void **o) { UNUSED(t); if (n) *n = 10; return SHCreateShellItemArrayFromIDLists(0, NULL, (IShellItemArray **)o) == S_OK && (SAME(i, &IID_IObjectArray) || SAME(i, &IID_IShellItemArray)) ? S_OK : E_NOINTERFACE; }
static HRESULT WINAPI dl_cat(ICustomDestinationList *t, LPCWSTR s, IObjectArray *a) { UNUSED(t); UNUSED(s); UNUSED(a); return S_OK; }
static HRESULT WINAPI dl_known(ICustomDestinationList *t, KNOWNDESTCATEGORY c) { UNUSED(t); UNUSED(c); return S_OK; }
static HRESULT WINAPI dl_tasks(ICustomDestinationList *t, IObjectArray *a) { UNUSED(t); UNUSED(a); return S_OK; }
static HRESULT WINAPI dl_ok(ICustomDestinationList *t) { UNUSED(t); return S_OK; }
static HRESULT WINAPI dl_removed(ICustomDestinationList *t, REFIID i, void **o) { return dl_begin(t, NULL, i, o); }
static ICustomDestinationListVtbl dl_table = { dl_query, dl_add, dl_release, dl_id, dl_begin, dl_cat, dl_known, dl_tasks, dl_ok, dl_removed, dl_id, dl_ok };
HRESULT destlist_new(REFIID i, void **o) { struct dest *d = mem_get(sizeof *d); *o = NULL; if (!d) return E_OUTOFMEMORY; d->i.lpVtbl = &dl_table; d->refs = 1; HRESULT r = dl_query(&d->i, i, o); dl_release(&d->i); return r; }

/* the picture under the pointer while something is dragged: the desktop's own pointer is shown instead */
struct dragger { IDropTargetHelper t; IDragSourceHelper2 s; LONG refs; };
#define DRGS(p) ((struct dragger *)((char *)(p) - offsetof(struct dragger, s)))
static HRESULT WINAPI dt_query(IDropTargetHelper *t, REFIID i, void **o) { *o = NULL; if (SAME(i, &IID_IDragSourceHelper) || SAME(i, &IID_IDragSourceHelper2)) return got(o, &((struct dragger *)t)->s); return SAME(i, &IID_IUnknown) || SAME(i, &IID_IDropTargetHelper) ? got(o, t) : E_NOINTERFACE; }
static ULONG WINAPI dt_add(IDropTargetHelper *t) { return (ULONG)InterlockedIncrement(&((struct dragger *)t)->refs); }
static ULONG WINAPI dt_release(IDropTargetHelper *t) { LONG n = InterlockedDecrement(&((struct dragger *)t)->refs); if (!n) mem_put(t); return (ULONG)n; }
static HRESULT WINAPI dt_enter(IDropTargetHelper *t, HWND w, IDataObject *d, POINT *p, DWORD e) { UNUSED(t); UNUSED(w); UNUSED(d); UNUSED(p); UNUSED(e); return S_OK; }
static HRESULT WINAPI dt_leave(IDropTargetHelper *t) { UNUSED(t); return S_OK; }
static HRESULT WINAPI dt_over(IDropTargetHelper *t, POINT *p, DWORD e) { UNUSED(t); UNUSED(p); UNUSED(e); return S_OK; }
static HRESULT WINAPI dt_drop(IDropTargetHelper *t, IDataObject *d, POINT *p, DWORD e) { UNUSED(t); UNUSED(d); UNUSED(p); UNUSED(e); return S_OK; }
static HRESULT WINAPI dt_show(IDropTargetHelper *t, WINBOOL on) { UNUSED(t); UNUSED(on); return S_OK; }
static IDropTargetHelperVtbl dt_table = { dt_query, dt_add, dt_release, dt_enter, dt_leave, dt_over, dt_drop, dt_show };
static HRESULT WINAPI ds_query(IDragSourceHelper2 *t, REFIID i, void **o) { return dt_query(&DRGS(t)->t, i, o); }
static ULONG WINAPI ds_add(IDragSourceHelper2 *t) { return dt_add(&DRGS(t)->t); }
static ULONG WINAPI ds_release(IDragSourceHelper2 *t) { return dt_release(&DRGS(t)->t); }
static HRESULT WINAPI ds_bitmap(IDragSourceHelper2 *t, LPSHDRAGIMAGE g, IDataObject *d) { UNUSED(t); UNUSED(d); if (g && g->hbmpDragImage) DeleteObject(g->hbmpDragImage); return S_OK; }
static HRESULT WINAPI ds_window(IDragSourceHelper2 *t, HWND w, POINT *p, IDataObject *d) { UNUSED(t); UNUSED(w); UNUSED(p); UNUSED(d); return S_OK; }
static HRESULT WINAPI ds_flags(IDragSourceHelper2 *t, DWORD f) { UNUSED(t); UNUSED(f); return S_OK; }
static IDragSourceHelper2Vtbl ds_table = { ds_query, ds_add, ds_release, ds_bitmap, ds_window, ds_flags };
HRESULT draghelper_new(REFIID i, void **o) { struct dragger *d = mem_get(sizeof *d); *o = NULL; if (!d) return E_OUTOFMEMORY; d->t.lpVtbl = &dt_table; d->s.lpVtbl = &ds_table; d->refs = 1; HRESULT r = dt_query(&d->t, i, o); dt_release(&d->t); return r; }

/* ---- IKnownFolderManager ------------------------------------------------------------------------------------------------------------------------------ */

struct kfm { IKnownFolderManager i; LONG refs; };
struct kf { IKnownFolder i; LONG refs; GUID id; };
static HRESULT WINAPI kf_query(IKnownFolder *t, REFIID i, void **o) { *o = NULL; return SAME(i, &IID_IUnknown) || SAME(i, &IID_IKnownFolder) ? got(o, t) : E_NOINTERFACE; }
static ULONG WINAPI kf_add(IKnownFolder *t) { return (ULONG)InterlockedIncrement(&((struct kf *)t)->refs); }
static ULONG WINAPI kf_release(IKnownFolder *t) { LONG n = InterlockedDecrement(&((struct kf *)t)->refs); if (!n) mem_put(t); return (ULONG)n; }
static HRESULT WINAPI kf_id(IKnownFolder *t, KNOWNFOLDERID *o) { *o = ((struct kf *)t)->id; return S_OK; }
static HRESULT WINAPI kf_cat(IKnownFolder *t, KF_CATEGORY *o) { UNUSED(t); *o = KF_CATEGORY_PERUSER; return S_OK; }
static HRESULT WINAPI kf_item(IKnownFolder *t, DWORD f, REFIID i, void **o) { return SHGetKnownFolderItem(&((struct kf *)t)->id, f, NULL, i, o); }
static HRESULT WINAPI kf_path(IKnownFolder *t, DWORD f, LPWSTR *o) { return SHGetKnownFolderPath(&((struct kf *)t)->id, f, NULL, o); }
static HRESULT WINAPI kf_setpath(IKnownFolder *t, DWORD f, LPCWSTR p) { UNUSED(t); UNUSED(f); UNUSED(p); return E_ACCESSDENIED; }
static HRESULT WINAPI kf_list(IKnownFolder *t, DWORD f, LPITEMIDLIST *o) { return SHGetKnownFolderIDList(&((struct kf *)t)->id, f, NULL, o); }
static HRESULT WINAPI kf_type(IKnownFolder *t, FOLDERTYPEID *o) { UNUSED(t); memset(o, 0, sizeof *o); return S_OK; }
static HRESULT WINAPI kf_redir(IKnownFolder *t, KF_REDIRECTION_CAPABILITIES *o) { UNUSED(t); *o = 0; return S_OK; }
static HRESULT WINAPI kf_def(IKnownFolder *t, KNOWNFOLDER_DEFINITION *o) { UNUSED(t); memset(o, 0, sizeof *o); o->category = KF_CATEGORY_PERUSER; return S_OK; }
static IKnownFolderVtbl kf_table = { kf_query, kf_add, kf_release, kf_id, kf_cat, kf_item, kf_path, kf_setpath, kf_list, kf_type, kf_redir, kf_def };
static HRESULT WINAPI km_query(IKnownFolderManager *t, REFIID i, void **o) { *o = NULL; return SAME(i, &IID_IUnknown) || SAME(i, &IID_IKnownFolderManager) ? got(o, t) : E_NOINTERFACE; }
static ULONG WINAPI km_add(IKnownFolderManager *t) { return (ULONG)InterlockedIncrement(&((struct kfm *)t)->refs); }
static ULONG WINAPI km_release(IKnownFolderManager *t) { LONG n = InterlockedDecrement(&((struct kfm *)t)->refs); if (!n) mem_put(t); return (ULONG)n; }
static HRESULT WINAPI km_from(IKnownFolderManager *t, int c, KNOWNFOLDERID *o) { UNUSED(t); UNUSED(c); UNUSED(o); return E_INVALIDARG; }
static HRESULT WINAPI km_to(IKnownFolderManager *t, REFKNOWNFOLDERID g, int *o) { UNUSED(t); UNUSED(g); UNUSED(o); return E_INVALIDARG; }
static HRESULT WINAPI km_ids(IKnownFolderManager *t, KNOWNFOLDERID **o, UINT *n) { UNUSED(t); *o = NULL; *n = 0; return S_OK; }
static HRESULT WINAPI km_get(IKnownFolderManager *t, REFKNOWNFOLDERID g, IKnownFolder **o)
{
	PWSTR p;
	UNUSED(t);
	*o = NULL;
	HRESULT r = SHGetKnownFolderPath(g, KF_FLAG_DONT_VERIFY, NULL, &p);
	if (FAILED(r)) return r;
	CoTaskMemFree(p);
	struct kf *k = mem_get(sizeof *k);
	if (!k) return E_OUTOFMEMORY;
	k->i.lpVtbl = &kf_table;
	k->refs = 1;
	k->id = *g;
	*o = &k->i;
	return S_OK;
}
static HRESULT WINAPI km_name(IKnownFolderManager *t, LPCWSTR n, IKnownFolder **o) { UNUSED(t); UNUSED(n); *o = NULL; return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND); }
static HRESULT WINAPI km_reg(IKnownFolderManager *t, REFKNOWNFOLDERID g, const KNOWNFOLDER_DEFINITION *d) { UNUSED(t); UNUSED(g); UNUSED(d); return E_ACCESSDENIED; }
static HRESULT WINAPI km_unreg(IKnownFolderManager *t, REFKNOWNFOLDERID g) { UNUSED(t); UNUSED(g); return E_ACCESSDENIED; }
static HRESULT WINAPI km_path(IKnownFolderManager *t, LPCWSTR p, FFFP_MODE m, IKnownFolder **o) { UNUSED(m); return km_name(t, p, o); }
static HRESULT WINAPI km_list(IKnownFolderManager *t, LPCITEMIDLIST p, IKnownFolder **o) { UNUSED(p); return km_name(t, NULL, o); }
static HRESULT WINAPI km_redir(IKnownFolderManager *t, REFKNOWNFOLDERID g, HWND w, KF_REDIRECT_FLAGS f, LPCWSTR p, UINT n, const KNOWNFOLDERID *x, LPWSTR *e) { UNUSED(t); UNUSED(g); UNUSED(w); UNUSED(f); UNUSED(p); UNUSED(n); UNUSED(x); if (e) *e = NULL; return E_ACCESSDENIED; }
static IKnownFolderManagerVtbl km_table = { km_query, km_add, km_release, km_from, km_to, km_ids, km_get, km_name, km_reg, km_unreg, km_path, km_list, km_redir };
HRESULT folders_new(REFIID i, void **o) { struct kfm *k = mem_get(sizeof *k); *o = NULL; if (!k) return E_OUTOFMEMORY; k->i.lpVtbl = &km_table; k->refs = 1; HRESULT r = km_query(&k->i, i, o); km_release(&k->i); return r; }
