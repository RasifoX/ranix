/* SPDX-License-Identifier: EUPL-1.2 */
/* data.c: data that changes hands: the clipboard as an object, lists of formats, drag and drop */
#include "ole.h"

/* ---- a list of formats ---------------------------------------------------------------------------------------------------- */

struct formats { IEnumFORMATETC i; LONG refs; int n, at; FORMATETC f[1]; };
static HRESULT WINAPI f_query(IEnumFORMATETC *t, REFIID i, void **o) { *o = NULL; return SAME(i, &IID_IUnknown) || SAME(i, &IID_IEnumFORMATETC) ? got(o, t) : E_NOINTERFACE; }
static ULONG WINAPI f_addref(IEnumFORMATETC *t) { return (ULONG)InterlockedIncrement(&((struct formats *)t)->refs); }
static ULONG WINAPI f_release(IEnumFORMATETC *t) { LONG n = InterlockedDecrement(&((struct formats *)t)->refs); if (!n) mem_put(t); return (ULONG)n; }
static HRESULT WINAPI f_next(IEnumFORMATETC *t, ULONG n, FORMATETC *o, ULONG *k) { struct formats *f = (struct formats *)t; ULONG c = 0; while (c < n && f->at < f->n) o[c++] = f->f[f->at++]; if (k) *k = c; return c == n ? S_OK : S_FALSE; }
static HRESULT WINAPI f_skip(IEnumFORMATETC *t, ULONG n) { struct formats *f = (struct formats *)t; int left = f->n - f->at; f->at += min((int)n, left); return (int)n <= left ? S_OK : S_FALSE; }
static HRESULT WINAPI f_reset(IEnumFORMATETC *t) { ((struct formats *)t)->at = 0; return S_OK; }
static HRESULT WINAPI f_clone(IEnumFORMATETC *, IEnumFORMATETC **);
static IEnumFORMATETCVtbl f_table = { f_query, f_addref, f_release, f_next, f_skip, f_reset, f_clone };
static IEnumFORMATETC *formats_new(const FORMATETC *f, int n)
{
	struct formats *e = mem_get(sizeof *e + (SIZE_T)n * sizeof *f);
	if (!e) return NULL;
	e->i.lpVtbl = &f_table;
	e->refs = 1;
	e->n = n;
	memcpy(e->f, f, (SIZE_T)n * sizeof *f);
	return &e->i;
}
static HRESULT WINAPI f_clone(IEnumFORMATETC *t, IEnumFORMATETC **o) { const struct formats *f = (const struct formats *)t; *o = formats_new(f->f, f->n); if (!*o) return E_OUTOFMEMORY; ((struct formats *)*o)->at = f->at; return S_OK; }

/* ---- what is on the clipboard, or was dropped, as an object -------------------------------------------------------------- */

struct data { IDataObject i; LONG refs; HGLOBAL drop; };        /* drop NULL: the clipboard */

static HGLOBAL copy_global(HGLOBAL g)
{
	SIZE_T n = GlobalSize(g);
	HGLOBAL c = GlobalAlloc(GMEM_MOVEABLE, n);
	const void *a = GlobalLock(g);
	void *b = c ? GlobalLock(c) : NULL;
	if (a && b) memcpy(b, a, n);
	if (a) GlobalUnlock(g);
	if (b) GlobalUnlock(c);
	return c;
}
EXPORT HANDLE WINAPI OleDuplicateData(HANDLE h, CLIPFORMAT f, UINT flags)
{
	UNUSED(flags);
	if (!h) return NULL;
	if (f == CF_BITMAP) return CopyImage(h, IMAGE_BITMAP, 0, 0, 0);
	if (f == CF_PALETTE || f == CF_METAFILEPICT) return NULL;
	if (f == CF_ENHMETAFILE) return CopyEnhMetaFileW(h, NULL);
	return copy_global(h);
}
static HRESULT WINAPI d_query(IDataObject *t, REFIID i, void **o) { *o = NULL; return SAME(i, &IID_IUnknown) || SAME(i, &IID_IDataObject) ? got(o, t) : E_NOINTERFACE; }
static ULONG WINAPI d_addref(IDataObject *t) { return (ULONG)InterlockedIncrement(&((struct data *)t)->refs); }
static ULONG WINAPI d_release(IDataObject *t) { struct data *d = (struct data *)t; LONG n = InterlockedDecrement(&d->refs); if (!n) { if (d->drop) GlobalFree(d->drop); mem_put(d); } return (ULONG)n; }
static BOOL medium_ok(const FORMATETC *f) { return f->tymed & (f->cfFormat == CF_BITMAP || f->cfFormat == CF_PALETTE ? TYMED_GDI : f->cfFormat == CF_ENHMETAFILE ? TYMED_ENHMF : f->cfFormat == CF_METAFILEPICT ? TYMED_MFPICT : TYMED_HGLOBAL | TYMED_ISTREAM); }
static HRESULT WINAPI d_has(IDataObject *t, FORMATETC *f)
{
	if (!f) return E_INVALIDARG;
	if (((struct data *)t)->drop ? f->cfFormat != CF_HDROP : !IsClipboardFormatAvailable(f->cfFormat)) return DV_E_FORMATETC;
	if (f->lindex != -1 && f->lindex != 0) return DV_E_LINDEX;
	if (f->dwAspect != DVASPECT_CONTENT) return DV_E_DVASPECT;
	return medium_ok(f) ? S_OK : DV_E_TYMED;
}
static HRESULT WINAPI d_get(IDataObject *t, FORMATETC *f, STGMEDIUM *m)
{
	struct data *d = (struct data *)t;
	HRESULT r = d_has(t, f);
	HANDLE h = NULL;
	if (!m) return E_INVALIDARG;
	memset(m, 0, sizeof *m);
	if (FAILED(r)) return r;
	if (d->drop) h = copy_global(d->drop);
	else {
		if (!OpenClipboard(NULL)) return CLIPBRD_E_CANT_OPEN;
		HANDLE g = GetClipboardData(f->cfFormat);
		if (g) h = OleDuplicateData(g, f->cfFormat, 0);
		CloseClipboard();
	}
	if (!h) return DV_E_FORMATETC;
	if (f->cfFormat == CF_BITMAP || f->cfFormat == CF_PALETTE) { m->tymed = TYMED_GDI; m->hBitmap = h; }
	else if (f->cfFormat == CF_ENHMETAFILE) { m->tymed = TYMED_ENHMF; m->hEnhMetaFile = h; }
	else if (f->tymed & TYMED_HGLOBAL) { m->tymed = TYMED_HGLOBAL; m->hGlobal = h; }
	else { m->tymed = TYMED_ISTREAM; r = CreateStreamOnHGlobal(h, TRUE, &m->pstm); if (FAILED(r)) GlobalFree(h); }
	return r;
}
static HRESULT WINAPI d_gethere(IDataObject *t, FORMATETC *f, STGMEDIUM *m) { UNUSED(t); UNUSED(f); UNUSED(m); return E_NOTIMPL; }
static HRESULT WINAPI d_canon(IDataObject *t, FORMATETC *f, FORMATETC *o) { UNUSED(t); if (!f || !o) return E_INVALIDARG; *o = *f; o->ptd = NULL; return DATA_S_SAMEFORMATETC; }
static HRESULT WINAPI d_set(IDataObject *t, FORMATETC *f, STGMEDIUM *m, BOOL own) { UNUSED(t); UNUSED(f); UNUSED(m); UNUSED(own); return E_NOTIMPL; }
static HRESULT WINAPI d_enum(IDataObject *t, DWORD dir, IEnumFORMATETC **o)
{
	FORMATETC f[64];
	int n = 0;
	if (!o) return E_INVALIDARG;
	*o = NULL;
	if (dir != DATADIR_GET) return E_NOTIMPL;
	if (((struct data *)t)->drop) f[n++] = (FORMATETC){ CF_HDROP, NULL, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
	else if (OpenClipboard(NULL)) {
		for (UINT k = 0; (k = EnumClipboardFormats(k)) && n < COUNT(f); ) f[n++] = (FORMATETC){ (CLIPFORMAT)k, NULL, DVASPECT_CONTENT, -1, k == CF_BITMAP || k == CF_PALETTE ? TYMED_GDI : k == CF_ENHMETAFILE ? TYMED_ENHMF : TYMED_HGLOBAL };
		CloseClipboard();
	}
	*o = formats_new(f, n);
	return *o ? S_OK : E_OUTOFMEMORY;
}
static HRESULT WINAPI d_advise(IDataObject *t, FORMATETC *f, DWORD a, IAdviseSink *s, DWORD *c) { UNUSED(t); UNUSED(f); UNUSED(a); UNUSED(s); UNUSED(c); return OLE_E_ADVISENOTSUPPORTED; }
static HRESULT WINAPI d_unadvise(IDataObject *t, DWORD c) { UNUSED(t); UNUSED(c); return OLE_E_ADVISENOTSUPPORTED; }
static HRESULT WINAPI d_enumadvise(IDataObject *t, IEnumSTATDATA **o) { UNUSED(t); if (o) *o = NULL; return OLE_E_ADVISENOTSUPPORTED; }
static IDataObjectVtbl d_table = { d_query, d_addref, d_release, d_get, d_gethere, d_has, d_canon, d_set, d_enum, d_advise, d_unadvise, d_enumadvise };
static IDataObject *data_new(HGLOBAL drop) { struct data *d = mem_get(sizeof *d); if (!d) return NULL; d->i.lpVtbl = &d_table; d->refs = 1; d->drop = drop; return &d->i; }
IDataObject *data_from_clipboard(void) { return data_new(NULL); }
IDataObject *data_from_drop(HDROP h) { return data_new((HGLOBAL)h); }

/* ---- the clipboard ------------------------------------------------------------------------------------------------------------ */

static HWND cwnd;                               /* window that owns what a program put there */
static IDataObject *cdata;

static HANDLE render(IDataObject *d, UINT f)
{
	FORMATETC e = { (CLIPFORMAT)f, NULL, DVASPECT_CONTENT, -1, f == CF_BITMAP || f == CF_PALETTE ? TYMED_GDI : f == CF_ENHMETAFILE ? TYMED_ENHMF : f == CF_METAFILEPICT ? TYMED_MFPICT : TYMED_HGLOBAL };
	STGMEDIUM m = { 0 };
	if (FAILED(IDataObject_GetData(d, &e, &m))) {
		if (e.tymed != TYMED_HGLOBAL) return NULL;
		e.tymed = TYMED_ISTREAM;
		if (FAILED(IDataObject_GetData(d, &e, &m))) return NULL;
	}
	if (m.tymed == TYMED_ISTREAM) {
		LARGE_INTEGER z = { 0 };
		ULARGE_INTEGER n = { 0 };
		IStream_Seek(m.pstm, z, STREAM_SEEK_END, &n);
		IStream_Seek(m.pstm, z, STREAM_SEEK_SET, NULL);
		HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, (SIZE_T)n.QuadPart);
		void *p = g ? GlobalLock(g) : NULL;
		if (p) { IStream_Read(m.pstm, p, (ULONG)n.QuadPart, NULL); GlobalUnlock(g); }
		ReleaseStgMedium(&m);
		return g;
	}
	if (m.pUnkForRelease) { HANDLE h = OleDuplicateData(m.hGlobal, (CLIPFORMAT)f, 0); ReleaseStgMedium(&m); return h; }
	return m.hGlobal;
}
static LRESULT CALLBACK clip_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
	switch (m) {
	case WM_RENDERFORMAT: if (cdata) { HANDLE g = render(cdata, (UINT)w); if (g) SetClipboardData((UINT)w, g); } return 0;
	case WM_RENDERALLFORMATS: if (OpenClipboard(h)) { if (GetClipboardOwner() == h) for (UINT f = 0; cdata && (f = EnumClipboardFormats(f)); ) { HANDLE g = render(cdata, f); if (g) SetClipboardData(f, g); } CloseClipboard(); } return 0;
	case WM_DESTROYCLIPBOARD: if (cdata) { IDataObject *d = cdata; cdata = NULL; IDataObject_Release(d); } return 0;
	}
	return DefWindowProcW(h, m, w, l);
}
static HWND clip_window(void)
{
	if (cwnd && IsWindow(cwnd)) return cwnd;
	WNDCLASSW c = { .lpfnWndProc = clip_proc, .hInstance = GetModuleHandleW(L"ole32.dll"), .lpszClassName = L"CLIPBRDWNDCLASS" };
	RegisterClassW(&c);
	return cwnd = CreateWindowExW(0, c.lpszClassName, NULL, WS_POPUP, 0, 0, 0, 0, HWND_MESSAGE, NULL, c.hInstance, NULL);
}
EXPORT HRESULT WINAPI OleSetClipboard(LPDATAOBJECT d)
{
	HWND h = clip_window();
	if (!h || !OpenClipboard(h)) return CLIPBRD_E_CANT_OPEN;
	EmptyClipboard();
	if (d) {
		IEnumFORMATETC *e = NULL;
		FORMATETC f;
		IDataObject_AddRef(d);
		cdata = d;
		if (SUCCEEDED(IDataObject_EnumFormatEtc(d, DATADIR_GET, &e)) && e) {
			while (IEnumFORMATETC_Next(e, 1, &f, NULL) == S_OK) { SetClipboardData(f.cfFormat, NULL); CoTaskMemFree(f.ptd); }
			IEnumFORMATETC_Release(e);
		}
	}
	CloseClipboard();
	return S_OK;
}
EXPORT HRESULT WINAPI OleGetClipboard(LPDATAOBJECT *o)
{
	if (!o) return E_INVALIDARG;
	if (cdata && GetClipboardOwner() == cwnd) { *o = cdata; IDataObject_AddRef(cdata); return S_OK; }
	*o = data_from_clipboard();
	return *o ? S_OK : E_OUTOFMEMORY;
}
EXPORT HRESULT WINAPI OleFlushClipboard(void)
{
	if (!cdata || !cwnd) return S_OK;
	SendMessageW(cwnd, WM_RENDERALLFORMATS, 0, 0);
	IDataObject *d = cdata;
	cdata = NULL;
	if (d) IDataObject_Release(d);
	return S_OK;
}
EXPORT HRESULT WINAPI OleIsCurrentClipboard(LPDATAOBJECT d) { return d && d == cdata && GetClipboardOwner() == cwnd ? S_OK : S_FALSE; }

EXPORT void WINAPI ReleaseStgMedium(LPSTGMEDIUM m)
{
	if (!m) return;
	BOOL mine = !m->pUnkForRelease;
	switch (m->tymed) {
	case TYMED_HGLOBAL: if (mine) GlobalFree(m->hGlobal); break;
	case TYMED_GDI: if (mine) DeleteObject(m->hBitmap); break;
	case TYMED_ENHMF: if (mine) DeleteEnhMetaFile(m->hEnhMetaFile); break;
	case TYMED_MFPICT: if (mine) GlobalFree(m->hMetaFilePict); break;
	case TYMED_FILE: if (mine && m->lpszFileName) DeleteFileW(m->lpszFileName); if (mine) CoTaskMemFree(m->lpszFileName); break;
	case TYMED_ISTREAM: if (m->pstm) IStream_Release(m->pstm); break;
	case TYMED_ISTORAGE: if (m->pstg) IStorage_Release(m->pstg); break;
	}
	m->tymed = TYMED_NULL;
	if (m->pUnkForRelease) { IUnknown *u = m->pUnkForRelease; m->pUnkForRelease = NULL; IUnknown_Release(u); }
}
EXPORT HRESULT WINAPI CopyStgMedium(const STGMEDIUM *s, STGMEDIUM *d)
{
	if (!s || !d) return E_INVALIDARG;
	*d = *s;
	d->pUnkForRelease = NULL;
	switch (s->tymed) {
	case TYMED_HGLOBAL: d->hGlobal = copy_global(s->hGlobal); return d->hGlobal ? S_OK : E_OUTOFMEMORY;
	case TYMED_GDI: d->hBitmap = CopyImage(s->hBitmap, IMAGE_BITMAP, 0, 0, 0); return d->hBitmap ? S_OK : E_OUTOFMEMORY;
	case TYMED_ISTREAM: IStream_AddRef(d->pstm); return S_OK;
	case TYMED_ISTORAGE: IStorage_AddRef(d->pstg); return S_OK;
	case TYMED_NULL: return S_OK;
	}
	return DV_E_TYMED;
}

/* ---- drag and drop ------------------------------------------------------------------------------------------------------------ */

static const WCHAR target_prop[] = L"OleDropTargetInterface";

EXPORT HRESULT WINAPI RegisterDragDrop(HWND h, LPDROPTARGET t)
{
	if (!IsWindow(h)) return DRAGDROP_E_INVALIDHWND;
	if (!t) return E_INVALIDARG;
	if (GetPropW(h, target_prop)) return DRAGDROP_E_ALREADYREGISTERED;
	IDropTarget_AddRef(t);
	if (!SetPropW(h, target_prop, t)) { IDropTarget_Release(t); return E_OUTOFMEMORY; }
	/* files from other programs come as WM_DROPFILES; user32 hands those of such a window to OleRtxDrop */
	SetWindowLongW(h, GWL_EXSTYLE, GetWindowLongW(h, GWL_EXSTYLE) | WS_EX_ACCEPTFILES);
	return S_OK;
}
EXPORT HRESULT WINAPI RevokeDragDrop(HWND h)
{
	if (!IsWindow(h)) return DRAGDROP_E_INVALIDHWND;
	IDropTarget *t = RemovePropW(h, target_prop);
	if (!t) return DRAGDROP_E_NOTREGISTERED;
	SetWindowLongW(h, GWL_EXSTYLE, GetWindowLongW(h, GWL_EXSTYLE) & ~WS_EX_ACCEPTFILES);
	IDropTarget_Release(t);
	return S_OK;
}
/* files were dropped on a window: takes the handle over when it answers TRUE */
EXPORT WINBOOL WINAPI OleRtxDrop(HWND h, HGLOBAL drop)
{
	IDropTarget *t = GetPropW(h, target_prop);
	POINT p = { 0, 0 };
	if (!t) return FALSE;
	const DROPFILES *f = GlobalLock(drop);
	if (f) { p = f->pt; if (!f->fNC) ClientToScreen(h, &p); GlobalUnlock(drop); }
	IDataObject *d = data_from_drop((HDROP)drop);
	if (!d) return FALSE;
	POINTL q = { p.x, p.y };
	DWORD e = DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK;
	IDropTarget_AddRef(t);
	if (SUCCEEDED(IDropTarget_DragEnter(t, d, MK_LBUTTON, q, &e)) && e != DROPEFFECT_NONE) {
		e = DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK;
		IDropTarget_DragOver(t, MK_LBUTTON, q, &e);
		if (e != DROPEFFECT_NONE) { e = DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK; IDropTarget_Drop(t, d, 0, q, &e); } else IDropTarget_DragLeave(t);
	} else IDropTarget_DragLeave(t);
	IDropTarget_Release(t);
	IDataObject_Release(d);
	return TRUE;
}

/* a drag that starts here and ends in a window of this process */
EXPORT HRESULT WINAPI DoDragDrop(LPDATAOBJECT d, LPDROPSOURCE s, DWORD may, LPDWORD effect)
{
	if (!d || !s || !effect) return E_INVALIDARG;
	HWND h = CreateWindowExW(0, L"Static", NULL, WS_POPUP, 0, 0, 0, 0, HWND_MESSAGE, NULL, NULL, NULL), over = NULL;
	IDropTarget *t = NULL;
	HRESULT r = S_OK;
	DWORD e = 0, keys;
	BOOL first = TRUE;
	*effect = 0;
	HCURSOR no = LoadCursorW(NULL, (LPCWSTR)IDC_NO), arrow = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW), cross = LoadCursorW(NULL, (LPCWSTR)IDC_CROSS);
	SetCapture(h);
	for (MSG m; ; ) {
		if (first) { m.message = WM_MOUSEMOVE; first = FALSE; }
		else { if (GetMessageW(&m, NULL, 0, 0) <= 0) { PostQuitMessage((int)m.wParam); r = DRAGDROP_S_CANCEL; break; } }
		BOOL mouse = m.message >= WM_MOUSEFIRST && m.message <= WM_MOUSELAST, key = m.message >= WM_KEYFIRST && m.message <= WM_KEYLAST;
		if (!mouse && !key) { TranslateMessage(&m); DispatchMessageW(&m); continue; }
		keys = (GetKeyState(VK_LBUTTON) < 0 ? MK_LBUTTON : 0) | (GetKeyState(VK_RBUTTON) < 0 ? MK_RBUTTON : 0) | (GetKeyState(VK_MBUTTON) < 0 ? MK_MBUTTON : 0) | (GetKeyState(VK_CONTROL) < 0 ? MK_CONTROL : 0) | (GetKeyState(VK_SHIFT) < 0 ? MK_SHIFT : 0) | (GetKeyState(VK_MENU) < 0 ? 0x20 : 0);
		HRESULT q = IDropSource_QueryContinueDrag(s, m.message == WM_KEYDOWN && m.wParam == VK_ESCAPE, keys);
		POINT p;
		GetCursorPos(&p);
		POINTL at = { p.x, p.y };
		HWND w = WindowFromPoint(p);
		IDropTarget *n = NULL;
		while (w && !(n = GetPropW(w, target_prop))) w = GetAncestor(w, GA_PARENT);
		if (w != over || n != t) {
			if (t) { IDropTarget_DragLeave(t); IDropTarget_Release(t); }
			over = w;
			t = n;
			e = may;
			if (t) { IDropTarget_AddRef(t); if (FAILED(IDropTarget_DragEnter(t, d, keys, at, &e))) e = 0; } else e = 0;
		} else if (t) { e = may; if (FAILED(IDropTarget_DragOver(t, keys, at, &e))) e = 0; }
		if (q == DRAGDROP_S_DROP) {
			if (t && e) { e = may; r = IDropTarget_Drop(t, d, keys, at, &e); *effect = e; } else if (t) IDropTarget_DragLeave(t);
			if (SUCCEEDED(r)) r = DRAGDROP_S_DROP;
			break;
		}
		if (q != S_OK) { if (t) IDropTarget_DragLeave(t); r = q; break; }
		if (IDropSource_GiveFeedback(s, e) == DRAGDROP_S_USEDEFAULTCURSORS) SetCursor(e ? e & DROPEFFECT_COPY ? cross : arrow : no);
	}
	if (t) IDropTarget_Release(t);
	if (GetCapture() == h) ReleaseCapture();
	DestroyWindow(h);
	return r;
}
