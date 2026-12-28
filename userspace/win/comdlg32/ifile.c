/* SPDX-License-Identifier: EUPL-1.2 */
/* ifile.c: IFileOpenDialog and IFileSaveDialog, with the controls a program adds (IFileDialogCustomize) */
#include "dlg.h"

/* of shell32: files as items */
__declspec(dllimport) HRESULT WINAPI ShellRtxItems(WCHAR *const *paths, int n, REFIID, void **);
__declspec(dllimport) HRESULT WINAPI ShellRtxItem(const WCHAR *path, REFIID, void **);

struct hear { IFileDialogEvents *e; DWORD id; struct hear *next; };
struct dlg { union { IFileOpenDialog o; IFileSaveDialog s; } i; IFileDialog2 two; IFileDialogCustomize c; IOleWindow w; LONG refs; struct ask *a; struct hear *hear; DWORD last; HRESULT end; BOOL closed; DWORD group; };
#define ME(t) ((struct dlg *)(t))
#define OF(t, f) ((struct dlg *)((char *)(t) - offsetof(struct dlg, f)))
static HRESULT text(LPWSTR *o, const WCHAR *s) { SIZE_T n; if (!o) return E_POINTER; if (!s) s = L""; n = (wcslen(s) + 1) * 2; if (!(*o = CoTaskMemAlloc(n))) return E_OUTOFMEMORY; memcpy(*o, s, n); return S_OK; }
static HRESULT set(WCHAR **d, LPCWSTR s) { mem_put(*d); *d = wcs_dup(s); return s && !*d ? E_OUTOFMEMORY : S_OK; }
static WCHAR *path_of(IShellItem *i) { WCHAR *p = NULL; return i && SUCCEEDED(IShellItem_GetDisplayName(i, SIGDN_FILESYSPATH, &p)) ? p : NULL; }

/* ---- what happens is told to those who listen ------------------------------------------------------------------------------------------ */

static BOOL may(struct ask *a)
{
	struct dlg *d = a->me;
	for (struct hear *h = d->hear, *n; h; h = n) { n = h->next; HRESULT r = IFileDialogEvents_OnFileOk(h->e, (IFileDialog *)&d->i); if (r == S_FALSE || (FAILED(r) && r != E_NOTIMPL)) return FALSE; }
	return !d->closed;
}
static void told(struct ask *a, int what, DWORD id, DWORD v)
{
	struct dlg *d = a->me;
	for (struct hear *h = d->hear, *n; h; h = n) {
		n = h->next;
		if (what == T_FOLDER) IFileDialogEvents_OnFolderChange(h->e, (IFileDialog *)&d->i);
		else if (what == T_SELECT) IFileDialogEvents_OnSelectionChange(h->e, (IFileDialog *)&d->i);
		else if (what == T_TYPE) IFileDialogEvents_OnTypeChange(h->e, (IFileDialog *)&d->i);
		else {
			IFileDialogControlEvents *c;
			if (FAILED(IFileDialogEvents_QueryInterface(h->e, &IID_IFileDialogControlEvents, (void **)&c))) continue;
			if (what == T_PRESS) IFileDialogControlEvents_OnButtonClicked(c, &d->c, id);
			else if (what == T_CHECK) IFileDialogControlEvents_OnCheckButtonToggled(c, &d->c, id, (BOOL)v);
			else if (what == T_ITEM) IFileDialogControlEvents_OnItemSelected(c, &d->c, id, v);
			IFileDialogControlEvents_Release(c);
		}
	}
}

/* ---- the dialog ---------------------------------------------------------------------------------------------------------------------------- */

static HRESULT query(struct dlg *d, REFIID i, void **o)
{
	if (!o) return E_POINTER;
	*o = NULL;
	if (SAME(i, &IID_IUnknown) || SAME(i, &IID_IFileDialog) || SAME(i, &IID_IModalWindow) || SAME(i, d->a->save ? &IID_IFileSaveDialog : &IID_IFileOpenDialog)) *o = &d->i;
	else if (SAME(i, &IID_IFileDialog2)) *o = &d->two;
	else if (SAME(i, &IID_IFileDialogCustomize)) *o = &d->c;
	else if (SAME(i, &IID_IOleWindow)) *o = &d->w;
	else return E_NOINTERFACE;
	InterlockedIncrement(&d->refs);
	return S_OK;
}
static ULONG release(struct dlg *d)
{
	LONG n = InterlockedDecrement(&d->refs);
	if (n) return (ULONG)n;
	for (struct hear *h = d->hear, *k; h; h = k) { k = h->next; IFileDialogEvents_Release(h->e); mem_put(h); }
	ask_free(d->a);
	mem_put(d);
	return 0;
}
static HRESULT WINAPI d_query(void *t, REFIID i, void **o) { return query(ME(t), i, o); }
static ULONG WINAPI d_add(void *t) { return (ULONG)InterlockedIncrement(&ME(t)->refs); }
static ULONG WINAPI d_release(void *t) { return release(ME(t)); }
static HRESULT WINAPI d_show(void *t, HWND owner)
{
	struct dlg *d = ME(t);
	d->a->owner = owner;
	d->closed = FALSE;
	d->end = HRESULT_FROM_WIN32(ERROR_CANCELLED);
	InterlockedIncrement(&d->refs);
	BOOL ok = ask_run(d->a);
	HRESULT r = ok ? S_OK : d->end;
	release(d);
	return r;
}
static HRESULT WINAPI d_types(void *t, UINT n, const COMDLG_FILTERSPEC *f)
{
	struct ask *a = ME(t)->a;
	if (!f && n) return E_INVALIDARG;
	if (a->ntype) return E_UNEXPECTED;
	a->name = mem_get(((SIZE_T)n + 1) * sizeof *a->name);
	a->spec = mem_get(((SIZE_T)n + 1) * sizeof *a->spec);
	if (!a->name || !a->spec) return E_OUTOFMEMORY;
	for (UINT i = 0; i < n; i++) { a->name[i] = wcs_dup(f[i].pszName ? f[i].pszName : L""); a->spec[i] = wcs_dup(f[i].pszSpec ? f[i].pszSpec : L"*"); a->ntype++; }
	if (!a->type) a->type = 1;
	return S_OK;
}
static HRESULT WINAPI d_type(void *t, UINT i) { struct ask *a = ME(t)->a; if (a->ctype && i >= 1 && (int)i <= a->ntype) { SendMessageW(a->ctype, CB_SETCURSEL, i - 1, 0); SendMessageW(a->h, WM_COMMAND, MAKEWPARAM(cmb1, CBN_SELCHANGE), (LPARAM)a->ctype); } a->type = (int)i; return S_OK; }
static HRESULT WINAPI d_gettype(void *t, UINT *i) { if (!i) return E_INVALIDARG; *i = (UINT)max(ME(t)->a->type, 0); return S_OK; }
static HRESULT WINAPI d_advise(void *t, IFileDialogEvents *e, DWORD *id) { struct dlg *d = ME(t); struct hear *h = e && id ? mem_get(sizeof *h) : NULL; if (!h) return E_INVALIDARG; IFileDialogEvents_AddRef(e); *h = (struct hear){ e, ++d->last, d->hear }; d->hear = h; *id = h->id; return S_OK; }
static HRESULT WINAPI d_unadvise(void *t, DWORD id) { for (struct hear **h = &ME(t)->hear; *h; h = &(*h)->next) if ((*h)->id == id) { struct hear *k = *h; *h = k->next; IFileDialogEvents_Release(k->e); mem_put(k); return S_OK; } return E_INVALIDARG; }
static HRESULT WINAPI d_options(void *t, FILEOPENDIALOGOPTIONS o) { ME(t)->a->opt = o; return S_OK; }
static HRESULT WINAPI d_getoptions(void *t, FILEOPENDIALOGOPTIONS *o) { if (!o) return E_INVALIDARG; *o = ME(t)->a->opt; return S_OK; }
static HRESULT WINAPI d_folder(void *t, IShellItem *i) { struct ask *a = ME(t)->a; WCHAR *p = path_of(i); if (!p) return E_INVALIDARG; BOOL ok = a->h ? ask_go(a, p) : wcslen(p) < FOLDER_MAX; if (ok && !a->h) wcs_copy(a->folder, p, COUNT(a->folder)); CoTaskMemFree(p); return ok ? S_OK : E_INVALIDARG; }
static HRESULT WINAPI d_default(void *t, IShellItem *i) { return *ME(t)->a->folder ? S_OK : d_folder(t, i); }
static HRESULT WINAPI d_getfolder(void *t, IShellItem **o) { struct ask *a = ME(t)->a; WCHAR b[1024]; if (!o) return E_POINTER; if (!*a->folder) { GetCurrentDirectoryW(COUNT(b), b); return ShellRtxItem(b, &IID_IShellItem, (void **)o); } return ShellRtxItem(a->folder, &IID_IShellItem, (void **)o); }
static HRESULT WINAPI d_current(void *t, IShellItem **o)
{
	struct ask *a = ME(t)->a;
	if (!o) return E_POINTER;
	*o = NULL;
	if (a->nout) return ShellRtxItem(a->out[0], &IID_IShellItem, (void **)o);
	ask_name(a);
	if (!a->file || !*a->file) return E_FAIL;
	SIZE_T n = wcslen(a->folder) + wcslen(a->file) + 2;
	AUTOFREE WCHAR *b = mem_get(n * sizeof *b);
	if (!b) return E_OUTOFMEMORY;
	if (a->file[0] == '\\' || (a->file[0] && a->file[1] == ':')) wcs_copy(b, a->file, n); else { wcs_copy(b, a->folder, n); SIZE_T k = wcslen(b); if (k && b[k - 1] != '\\') b[k++] = '\\'; wcs_copy(b + k, a->file, n - k); }
	return ShellRtxItem(b, &IID_IShellItem, (void **)o);
}
static HRESULT WINAPI d_name(void *t, LPCWSTR s) { struct ask *a = ME(t)->a; file_set(a, s); if (a->ename) SetWindowTextW(a->ename, s ? s : L""); return S_OK; }
static HRESULT WINAPI d_getname(void *t, LPWSTR *o) { ask_name(ME(t)->a); return text(o, ME(t)->a->file); }
static HRESULT WINAPI d_title(void *t, LPCWSTR s) { struct ask *a = ME(t)->a; if (a->h) SetWindowTextW(a->h, s); return set(&a->title, s); }
static HRESULT WINAPI d_oklabel(void *t, LPCWSTR s) { struct ask *a = ME(t)->a; if (a->bok) SetWindowTextW(a->bok, s); return set(&a->ok, s); }
static HRESULT WINAPI d_namelabel(void *t, LPCWSTR s) { struct ask *a = ME(t)->a; if (a->lname) SetWindowTextW(a->lname, s); return set(&a->label, s); }
static HRESULT WINAPI d_result(void *t, IShellItem **o) { struct ask *a = ME(t)->a; if (!o) return E_POINTER; *o = NULL; return a->nout ? ShellRtxItem(a->out[0], &IID_IShellItem, (void **)o) : E_UNEXPECTED; }
static HRESULT WINAPI d_place(void *t, IShellItem *i, FDAP p) { UNUSED(t); UNUSED(i); UNUSED(p); return S_OK; }
static HRESULT WINAPI d_ext(void *t, LPCWSTR s) { return set(&ME(t)->a->ext, s); }
static HRESULT WINAPI d_close(void *t, HRESULT r) { struct dlg *d = ME(t); d->end = r; d->closed = TRUE; if (d->a->h) EndDialog(d->a->h, SUCCEEDED(r) && d->a->nout ? IDOK : IDCANCEL); return S_OK; }
static HRESULT WINAPI d_guid(void *t, REFGUID g) { UNUSED(t); UNUSED(g); return S_OK; }
static HRESULT WINAPI d_clear(void *t) { UNUSED(t); return S_OK; }
static HRESULT WINAPI d_filter(void *t, IShellItemFilter *f) { UNUSED(t); UNUSED(f); return E_NOTIMPL; }
static HRESULT WINAPI o_results(void *t, IShellItemArray **o) { struct ask *a = ME(t)->a; if (!o) return E_POINTER; *o = NULL; return a->nout ? ShellRtxItems(a->out, a->nout, &IID_IShellItemArray, (void **)o) : E_UNEXPECTED; }
static HRESULT WINAPI o_selected(void *t, IShellItemArray **o) { IShellItem *i; HRESULT r; if (ME(t)->a->nout) return o_results(t, o); if (!o) return E_POINTER; *o = NULL; r = d_current(t, &i); if (FAILED(r)) return r; WCHAR *p = path_of(i); r = p ? ShellRtxItems(&p, 1, &IID_IShellItemArray, (void **)o) : E_FAIL; CoTaskMemFree(p); IShellItem_Release(i); return r; }
static HRESULT WINAPI s_as(void *t, IShellItem *i) { WCHAR *p = path_of(i); if (!p) return E_INVALIDARG; file_set(ME(t)->a, p); CoTaskMemFree(p); return S_OK; }
static HRESULT WINAPI s_props(void *t, IPropertyStore *s) { UNUSED(t); UNUSED(s); return S_OK; }
static HRESULT WINAPI s_collect(void *t, IPropertyDescriptionList *l, BOOL b) { UNUSED(t); UNUSED(l); UNUSED(b); return S_OK; }
static HRESULT WINAPI s_getprops(void *t, IPropertyStore **o) { UNUSED(t); if (o) *o = NULL; return E_NOTIMPL; }
static HRESULT WINAPI s_apply(void *t, IShellItem *i, IPropertyStore *s, HWND h, IFileOperationProgressSink *p) { UNUSED(t); UNUSED(i); UNUSED(s); UNUSED(h); UNUSED(p); return S_OK; }

/* the same functions behind two addresses of the object */
#define COMMON(p) (void *)p##query, (void *)p##add, (void *)p##release, (void *)p##show, (void *)p##types, (void *)p##type, (void *)p##gettype, (void *)p##advise, (void *)p##unadvise, (void *)p##options, (void *)p##getoptions, (void *)p##default, (void *)p##folder, (void *)p##getfolder, (void *)p##current, (void *)p##name, (void *)p##getname, (void *)p##title, (void *)p##oklabel, (void *)p##namelabel, (void *)p##result, (void *)p##place, (void *)p##ext, (void *)p##close, (void *)p##guid, (void *)p##clear, (void *)p##filter
static void *const open_table[] = { COMMON(d_), (void *)o_results, (void *)o_selected };
static void *const save_table[] = { COMMON(d_), (void *)s_as, (void *)s_props, (void *)s_collect, (void *)s_getprops, (void *)s_apply };
#define TWO(n, args, pass) static HRESULT WINAPI t_##n args { return d_##n pass; }
#define M(t) OF(t, two)
static ULONG WINAPI t_add(void *t) { return d_add(M(t)); }
static ULONG WINAPI t_release(void *t) { return d_release(M(t)); }
TWO(query, (void *t, REFIID i, void **o), (M(t), i, o))
TWO(show, (void *t, HWND h), (M(t), h))
TWO(types, (void *t, UINT n, const COMDLG_FILTERSPEC *f), (M(t), n, f))
TWO(type, (void *t, UINT i), (M(t), i))
TWO(gettype, (void *t, UINT *i), (M(t), i))
TWO(advise, (void *t, IFileDialogEvents *e, DWORD *i), (M(t), e, i))
TWO(unadvise, (void *t, DWORD i), (M(t), i))
TWO(options, (void *t, FILEOPENDIALOGOPTIONS o), (M(t), o))
TWO(getoptions, (void *t, FILEOPENDIALOGOPTIONS *o), (M(t), o))
TWO(default, (void *t, IShellItem *i), (M(t), i))
TWO(folder, (void *t, IShellItem *i), (M(t), i))
TWO(getfolder, (void *t, IShellItem **i), (M(t), i))
TWO(current, (void *t, IShellItem **i), (M(t), i))
TWO(name, (void *t, LPCWSTR s), (M(t), s))
TWO(getname, (void *t, LPWSTR *s), (M(t), s))
TWO(title, (void *t, LPCWSTR s), (M(t), s))
TWO(oklabel, (void *t, LPCWSTR s), (M(t), s))
TWO(namelabel, (void *t, LPCWSTR s), (M(t), s))
TWO(result, (void *t, IShellItem **i), (M(t), i))
TWO(place, (void *t, IShellItem *i, FDAP p), (M(t), i, p))
TWO(ext, (void *t, LPCWSTR s), (M(t), s))
TWO(close, (void *t, HRESULT r), (M(t), r))
TWO(guid, (void *t, REFGUID g), (M(t), g))
TWO(clear, (void *t), (M(t)))
TWO(filter, (void *t, IShellItemFilter *f), (M(t), f))
static HRESULT WINAPI t_cancel(void *t, LPCWSTR s) { struct ask *a = M(t)->a; if (a->bcancel) SetWindowTextW(a->bcancel, s); return set(&a->cancel, s); }
static HRESULT WINAPI t_root(void *t, IShellItem *i) { UNUSED(t); UNUSED(i); return S_OK; }
static void *const two_table[] = { COMMON(t_), (void *)t_cancel, (void *)t_root };

static HRESULT WINAPI w_query(IOleWindow *t, REFIID i, void **o) { return query(OF(t, w), i, o); }
static ULONG WINAPI w_add(IOleWindow *t) { return d_add(OF(t, w)); }
static ULONG WINAPI w_release(IOleWindow *t) { return release(OF(t, w)); }
static HRESULT WINAPI w_window(IOleWindow *t, HWND *h) { if (!h) return E_POINTER; *h = OF(t, w)->a->h; return *h ? S_OK : E_FAIL; }
static HRESULT WINAPI w_help(IOleWindow *t, BOOL b) { UNUSED(t); UNUSED(b); return E_NOTIMPL; }
static IOleWindowVtbl w_table = { w_query, w_add, w_release, w_window, w_help };

/* ---- controls of the program ------------------------------------------------------------------------------------------------------------------ */

static struct custom *find(IFileDialogCustomize *t, DWORD id) { struct custom *k = OF(t, c)->a->custom; while (k && k->id != id) k = k->next; return k; }
static HRESULT put(IFileDialogCustomize *t, int kind, DWORD id, LPCWSTR s, BOOL on)
{
	struct ask *a = OF(t, c)->a;
	struct custom **e = &a->custom, *k;
	if (find(t, id)) return E_INVALIDARG;
	if (!(k = mem_get(sizeof *k))) return E_OUTOFMEMORY;
	*k = (struct custom){ .kind = kind, .id = id, .text = wcs_dup(s ? s : L""), .checked = on };
	while (*e) e = &(*e)->next;
	*e = k;
	if (a->h) { custom_show(a, k); ask_layout(a); }
	return S_OK;
}
#define C IFileDialogCustomize *t
static HRESULT WINAPI c_query(C, REFIID i, void **o) { return query(OF(t, c), i, o); }
static ULONG WINAPI c_add(C) { return d_add(OF(t, c)); }
static ULONG WINAPI c_release(C) { return release(OF(t, c)); }
static HRESULT WINAPI c_dropdown(C, DWORD i) { UNUSED(t); UNUSED(i); return S_OK; }
static HRESULT WINAPI c_menu(C, DWORD i, LPCWSTR s) { return put(t, C_MENU, i, s, FALSE); }
static HRESULT WINAPI c_push(C, DWORD i, LPCWSTR s) { return put(t, C_BUTTON, i, s, FALSE); }
static HRESULT WINAPI c_combo(C, DWORD i) { return put(t, C_COMBO, i, NULL, FALSE); }
static HRESULT WINAPI c_radio(C, DWORD i) { return put(t, C_RADIO, i, NULL, FALSE); }
static HRESULT WINAPI c_check(C, DWORD i, LPCWSTR s, BOOL on) { return put(t, C_CHECK, i, s, on); }
static HRESULT WINAPI c_edit(C, DWORD i, LPCWSTR s) { return put(t, C_EDIT, i, s, FALSE); }
static HRESULT WINAPI c_separator(C, DWORD i) { return put(t, C_SEPARATOR, i, NULL, FALSE); }
static HRESULT WINAPI c_text(C, DWORD i, LPCWSTR s) { return put(t, C_TEXT, i, s, FALSE); }
static HRESULT WINAPI c_label(C, DWORD i, LPCWSTR s) { struct custom *k = find(t, i); if (!k) return E_INVALIDARG; if (k->h) SetWindowTextW(k->h, s); return set(&k->text, s); }
static HRESULT WINAPI c_state(C, DWORD i, CDCONTROLSTATEF *s) { struct custom *k = find(t, i); if (!k || !s) return E_INVALIDARG; *s = (k->dead ? 0 : CDCS_ENABLED) | (k->gone ? 0 : CDCS_VISIBLE); return S_OK; }
static HRESULT WINAPI c_setstate(C, DWORD i, CDCONTROLSTATEF s) { struct custom *k = find(t, i); if (!k) return E_INVALIDARG; k->dead = !(s & CDCS_ENABLED); k->gone = !(s & CDCS_VISIBLE); if (k->h) { EnableWindow(k->h, !k->dead); ask_layout(OF(t, c)->a); } return S_OK; }
static HRESULT WINAPI c_gettext(C, DWORD i, WCHAR **o) { struct custom *k = find(t, i); return k ? text(o, k->text) : E_INVALIDARG; }
static HRESULT WINAPI c_settext(C, DWORD i, LPCWSTR s) { return c_label(t, i, s); }
static HRESULT WINAPI c_getcheck(C, DWORD i, BOOL *o) { struct custom *k = find(t, i); if (!k || !o) return E_INVALIDARG; *o = k->checked; return S_OK; }
static HRESULT WINAPI c_setcheck(C, DWORD i, BOOL on) { struct custom *k = find(t, i); if (!k) return E_INVALIDARG; k->checked = on; if (k->h) SendMessageW(k->h, BM_SETCHECK, on != 0, 0); return S_OK; }
static HRESULT WINAPI c_item(C, DWORD i, DWORD id, LPCWSTR s)
{
	struct custom *k = find(t, i);
	struct citem **e, *n;
	if (!k) return E_INVALIDARG;
	for (e = &k->items; *e; e = &(*e)->next) if ((*e)->id == id) return E_INVALIDARG;
	if (!(n = mem_get(sizeof *n))) return E_OUTOFMEMORY;
	*n = (struct citem){ .id = id, .text = wcs_dup(s ? s : L"") };
	*e = n;
	if (k->h && k->kind != C_MENU) SendMessageW(k->h, CB_ADDSTRING, 0, (LPARAM)n->text);
	return S_OK;
}
static HRESULT WINAPI c_remove(C, DWORD i, DWORD id) { struct custom *k = find(t, i); int at = 0; if (!k) return E_INVALIDARG; for (struct citem **e = &k->items; *e; e = &(*e)->next, at++) if ((*e)->id == id) { struct citem *n = *e; *e = n->next; mem_put(n->text); mem_put(n); if (k->h && k->kind != C_MENU) SendMessageW(k->h, CB_DELETESTRING, (WPARAM)at, 0); return S_OK; } return E_INVALIDARG; }
static HRESULT WINAPI c_empty(C, DWORD i) { struct custom *k = find(t, i); if (!k) return E_INVALIDARG; while (k->items) c_remove(t, i, k->items->id); return S_OK; }
static HRESULT WINAPI c_istate(C, DWORD i, DWORD id, CDCONTROLSTATEF *s) { UNUSED(id); if (!find(t, i) || !s) return E_INVALIDARG; *s = CDCS_ENABLED | CDCS_VISIBLE; return S_OK; }
static HRESULT WINAPI c_setistate(C, DWORD i, DWORD id, CDCONTROLSTATEF s) { UNUSED(t); UNUSED(i); UNUSED(id); UNUSED(s); return E_NOTIMPL; }
static HRESULT WINAPI c_getitem(C, DWORD i, DWORD *id) { struct custom *k = find(t, i); if (!k || !id) return E_INVALIDARG; *id = k->chosen; return S_OK; }
static HRESULT WINAPI c_setitem(C, DWORD i, DWORD id) { struct custom *k = find(t, i); int at = 0; if (!k) return E_INVALIDARG; for (struct citem *n = k->items; n; n = n->next, at++) if (n->id == id) { k->chosen = id; if (k->h) SendMessageW(k->h, CB_SETCURSEL, (WPARAM)at, 0); return S_OK; } return E_INVALIDARG; }
static HRESULT WINAPI c_group(C, DWORD i, LPCWSTR s) { return put(t, C_GROUP, i, s, FALSE); }
static HRESULT WINAPI c_endgroup(C) { UNUSED(t); return S_OK; }
static HRESULT WINAPI c_prominent(C, DWORD i) { return find(t, i) ? S_OK : E_INVALIDARG; }
static HRESULT WINAPI c_itemtext(C, DWORD i, DWORD id, LPCWSTR s) { struct custom *k = find(t, i); for (struct citem *n = k ? k->items : NULL; n; n = n->next) if (n->id == id) return set(&n->text, s); return E_INVALIDARG; }
static IFileDialogCustomizeVtbl c_table = { c_query, c_add, c_release, c_dropdown, c_menu, c_push, c_combo, c_radio, c_check, c_edit, c_separator, c_text, c_label, c_state, c_setstate, c_gettext, c_settext, c_getcheck, c_setcheck, c_item, c_remove, c_empty, c_istate, c_setistate, c_getitem, c_setitem, c_group, c_endgroup, c_prominent, c_itemtext };

/* ---- making them ------------------------------------------------------------------------------------------------------------------------------- */

static HRESULT make(BOOL save, IUnknown *outer, REFIID i, void **o)
{
	*o = NULL;
	if (outer) return CLASS_E_NOAGGREGATION;
	struct dlg *d = mem_get(sizeof *d);
	struct ask *a = mem_get(sizeof *a);
	if (!d || !a) { mem_put(d); mem_put(a); return E_OUTOFMEMORY; }
	*a = (struct ask){ .save = save, .me = d, .may = may, .told = told, .opt = FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR | (save ? FOS_OVERWRITEPROMPT | FOS_NOREADONLYRETURN : FOS_FILEMUSTEXIST) };
	*d = (struct dlg){ .refs = 1, .a = a };
	*(const void **)&d->i = save ? (const void *)save_table : (const void *)open_table;
	*(const void **)&d->two = two_table;
	d->c.lpVtbl = &c_table;
	d->w.lpVtbl = &w_table;
	HRESULT r = query(d, i, o);
	release(d);
	return r;
}
static HRESULT WINAPI f_query(IClassFactory *t, REFIID i, void **o) { if (!o) return E_POINTER; *o = SAME(i, &IID_IUnknown) || SAME(i, &IID_IClassFactory) ? t : NULL; return *o ? S_OK : E_NOINTERFACE; }
static ULONG WINAPI f_ref(IClassFactory *t) { UNUSED(t); return 2; }
static HRESULT WINAPI f_open(IClassFactory *t, IUnknown *u, REFIID i, void **o) { UNUSED(t); return o ? make(FALSE, u, i, o) : E_POINTER; }
static HRESULT WINAPI f_save(IClassFactory *t, IUnknown *u, REFIID i, void **o) { UNUSED(t); return o ? make(TRUE, u, i, o) : E_POINTER; }
static HRESULT WINAPI f_lock(IClassFactory *t, BOOL b) { UNUSED(t); UNUSED(b); return S_OK; }
static IClassFactoryVtbl open_factory = { f_query, f_ref, f_ref, f_open, f_lock }, save_factory = { f_query, f_ref, f_ref, f_save, f_lock };
static IClassFactory factory[2] = { { &open_factory }, { &save_factory } };
EXPORT HRESULT WINAPI DllGetClassObject(REFCLSID c, REFIID i, void **o)
{
	if (!o) return E_POINTER;
	*o = NULL;
	if (SAME(c, &CLSID_FileOpenDialog)) return f_query(&factory[0], i, o);
	if (SAME(c, &CLSID_FileSaveDialog)) return f_query(&factory[1], i, o);
	return CLASS_E_CLASSNOTAVAILABLE;
}
EXPORT HRESULT WINAPI DllCanUnloadNow(void) { return S_FALSE; }
