/* SPDX-License-Identifier: EUPL-1.2 */
/* ole.c: OleInitialize and the calls of OLE documents, which mostly say that there is no such thing here */
#include "ole.h"


EXPORT HRESULT WINAPI OleInitialize(LPVOID r) { return CoInitializeEx(r, COINIT_APARTMENTTHREADED); }
EXPORT void WINAPI OleUninitialize(void) { CoUninitialize(); }
EXPORT DWORD WINAPI OleBuildVersion(void) { return 23 << 16 | 639; }

EXPORT HRESULT WINAPI CreateBindCtx(DWORD r, LPBC *o) { UNUSED(r); if (o) *o = NULL; return E_NOTIMPL; }
EXPORT HRESULT WINAPI CreateItemMoniker(LPCOLESTR a, LPCOLESTR b, LPMONIKER *o) { UNUSED(a); UNUSED(b); if (o) *o = NULL; return E_NOTIMPL; }
EXPORT HRESULT WINAPI CreateFileMoniker(LPCOLESTR a, LPMONIKER *o) { UNUSED(a); if (o) *o = NULL; return E_NOTIMPL; }
EXPORT HRESULT WINAPI MkParseDisplayName(LPBC b, LPCOLESTR n, ULONG *k, LPMONIKER *o) { UNUSED(b); UNUSED(n); if (k) *k = 0; if (o) *o = NULL; return MK_E_SYNTAX; }
EXPORT HRESULT WINAPI CoGetObject(LPCWSTR n, BIND_OPTS *b, REFIID i, void **o) { UNUSED(n); UNUSED(b); UNUSED(i); if (o) *o = NULL; return MK_E_SYNTAX; }
EXPORT HRESULT WINAPI GetClassFile(LPCOLESTR n, CLSID *c) { UNUSED(n); UNUSED(c); return MK_E_INVALIDEXTENSION; }

/* the table of running objects: what the program registers, only this process sees */
struct running { struct running *next; DWORD id; IUnknown *u; IMoniker *m; };
static struct running *running;
static DWORD next_id = 1;
static HRESULT WINAPI rot_query(IRunningObjectTable *t, REFIID i, void **o) { *o = NULL; return SAME(i, &IID_IUnknown) || SAME(i, &IID_IRunningObjectTable) ? got(o, t) : E_NOINTERFACE; }
static ULONG WINAPI rot_ref(IRunningObjectTable *t) { UNUSED(t); return 2; }
static HRESULT WINAPI rot_register(IRunningObjectTable *t, DWORD f, IUnknown *u, IMoniker *m, DWORD *id)
{
	struct running *r = mem_get(sizeof *r);
	UNUSED(t); UNUSED(f);
	if (!r) return E_OUTOFMEMORY;
	if (u) IUnknown_AddRef(u);
	if (m) IMoniker_AddRef(m);
	*r = (struct running){ running, next_id++, u, m };
	running = r;
	*id = r->id;
	return S_OK;
}
static HRESULT WINAPI rot_revoke(IRunningObjectTable *t, DWORD id)
{
	UNUSED(t);
	for (struct running **p = &running; *p; p = &(*p)->next) if ((*p)->id == id) { struct running *r = *p; *p = r->next; if (r->u) IUnknown_Release(r->u); if (r->m) IMoniker_Release(r->m); mem_put(r); return S_OK; }
	return E_INVALIDARG;
}
static HRESULT WINAPI rot_is(IRunningObjectTable *t, IMoniker *m) { UNUSED(t); for (struct running *r = running; r; r = r->next) if (r->m && IMoniker_IsEqual(r->m, m) == S_OK) return S_OK; return S_FALSE; }
static HRESULT WINAPI rot_get(IRunningObjectTable *t, IMoniker *m, IUnknown **o) { UNUSED(t); *o = NULL; for (struct running *r = running; r; r = r->next) if (r->m && IMoniker_IsEqual(r->m, m) == S_OK) { *o = r->u; IUnknown_AddRef(r->u); return S_OK; } return MK_E_UNAVAILABLE; }
static HRESULT WINAPI rot_note(IRunningObjectTable *t, DWORD id, FILETIME *f) { UNUSED(t); UNUSED(id); UNUSED(f); return S_OK; }
static HRESULT WINAPI rot_time(IRunningObjectTable *t, IMoniker *m, FILETIME *f) { UNUSED(t); UNUSED(m); UNUSED(f); return MK_E_UNAVAILABLE; }
static HRESULT WINAPI rot_enum(IRunningObjectTable *t, IEnumMoniker **o) { UNUSED(t); if (o) *o = NULL; return E_NOTIMPL; }
static IRunningObjectTableVtbl rot_table = { rot_query, rot_ref, rot_ref, rot_register, rot_revoke, rot_is, rot_get, rot_note, rot_time, rot_enum };
static IRunningObjectTable rot = { &rot_table };
EXPORT HRESULT WINAPI GetRunningObjectTable(DWORD r, LPRUNNINGOBJECTTABLE *o) { UNUSED(r); if (!o) return E_INVALIDARG; *o = &rot; return S_OK; }

EXPORT HRESULT WINAPI StgCreateDocfile(const WCHAR *n, DWORD m, DWORD r, IStorage **o) { UNUSED(n); UNUSED(m); UNUSED(r); if (o) *o = NULL; return STG_E_UNIMPLEMENTEDFUNCTION; }
EXPORT HRESULT WINAPI StgCreateDocfileOnILockBytes(ILockBytes *b, DWORD m, DWORD r, IStorage **o) { UNUSED(b); UNUSED(m); UNUSED(r); if (o) *o = NULL; return STG_E_UNIMPLEMENTEDFUNCTION; }
EXPORT HRESULT WINAPI StgOpenStorage(const WCHAR *n, IStorage *p, DWORD m, SNB s, DWORD r, IStorage **o) { UNUSED(n); UNUSED(p); UNUSED(m); UNUSED(s); UNUSED(r); if (o) *o = NULL; return STG_E_FILENOTFOUND; }
EXPORT HRESULT WINAPI StgOpenStorageOnILockBytes(ILockBytes *b, IStorage *p, DWORD m, SNB s, DWORD r, IStorage **o) { UNUSED(b); UNUSED(p); UNUSED(m); UNUSED(s); UNUSED(r); if (o) *o = NULL; return STG_E_UNIMPLEMENTEDFUNCTION; }
EXPORT HRESULT WINAPI StgOpenStorageEx(const WCHAR *n, DWORD m, DWORD f, DWORD a, STGOPTIONS *op, PSECURITY_DESCRIPTOR s, REFIID i, void **o) { UNUSED(n); UNUSED(m); UNUSED(f); UNUSED(a); UNUSED(op); UNUSED(s); UNUSED(i); if (o) *o = NULL; return STG_E_FILENOTFOUND; }
EXPORT HRESULT WINAPI StgCreateStorageEx(const WCHAR *n, DWORD m, DWORD f, DWORD a, STGOPTIONS *op, PSECURITY_DESCRIPTOR s, REFIID i, void **o) { UNUSED(n); UNUSED(m); UNUSED(f); UNUSED(a); UNUSED(op); UNUSED(s); UNUSED(i); if (o) *o = NULL; return STG_E_UNIMPLEMENTEDFUNCTION; }
EXPORT HRESULT WINAPI StgIsStorageFile(const WCHAR *n) { UNUSED(n); return S_FALSE; }
EXPORT HRESULT WINAPI CreateILockBytesOnHGlobal(HGLOBAL h, WINBOOL d, ILockBytes **o) { UNUSED(h); UNUSED(d); if (o) *o = NULL; return E_NOTIMPL; }
EXPORT HRESULT WINAPI GetHGlobalFromILockBytes(ILockBytes *b, HGLOBAL *h) { UNUSED(b); UNUSED(h); return E_INVALIDARG; }
EXPORT HRESULT WINAPI ReadClassStg(IStorage *s, CLSID *c) { UNUSED(s); UNUSED(c); return E_NOTIMPL; }
EXPORT HRESULT WINAPI WriteClassStg(IStorage *s, REFCLSID c) { UNUSED(s); UNUSED(c); return E_NOTIMPL; }
EXPORT HRESULT WINAPI ReadClassStm(IStream *s, CLSID *c) { ULONG n = 0; if (!s || !c) return E_INVALIDARG; HRESULT r = IStream_Read(s, c, sizeof *c, &n); return FAILED(r) ? r : n == sizeof *c ? S_OK : STG_E_READFAULT; }
EXPORT HRESULT WINAPI WriteClassStm(IStream *s, REFCLSID c) { return s ? IStream_Write(s, c, sizeof *c, NULL) : E_INVALIDARG; }
EXPORT HRESULT WINAPI OleSaveToStream(IPersistStream *p, IStream *s) { CLSID c; HRESULT r = IPersistStream_GetClassID(p, &c); if (SUCCEEDED(r)) r = WriteClassStm(s, &c); return FAILED(r) ? r : IPersistStream_Save(p, s, FALSE); }
EXPORT HRESULT WINAPI OleLoadFromStream(IStream *s, REFIID i, void **o)
{
	CLSID c;
	IPersistStream *p;
	*o = NULL;
	HRESULT r = ReadClassStm(s, &c);
	if (FAILED(r) || FAILED(r = CoCreateInstance(&c, NULL, CLSCTX_INPROC_SERVER, &IID_IPersistStream, (void **)&p))) return r;
	r = IPersistStream_Load(p, s);
	if (SUCCEEDED(r)) r = IPersistStream_QueryInterface(p, i, o);
	IPersistStream_Release(p);
	return r;
}
EXPORT HRESULT WINAPI OleRun(LPUNKNOWN u) { IRunnableObject *r; if (!u || FAILED(IUnknown_QueryInterface(u, &IID_IRunnableObject, (void **)&r))) return S_OK; HRESULT h = IRunnableObject_Run(r, NULL); IRunnableObject_Release(r); return h; }
EXPORT WINBOOL WINAPI OleIsRunning(LPOLEOBJECT o) { UNUSED(o); return TRUE; }
EXPORT HRESULT WINAPI OleLockRunning(LPUNKNOWN u, WINBOOL a, WINBOOL b) { UNUSED(u); UNUSED(a); UNUSED(b); return S_OK; }
EXPORT HRESULT WINAPI OleSetContainedObject(LPUNKNOWN u, WINBOOL a) { UNUSED(u); UNUSED(a); return S_OK; }
EXPORT HRESULT WINAPI OleDraw(LPUNKNOWN u, DWORD a, HDC dc, LPCRECT r) { IViewObject *v; if (!u || FAILED(IUnknown_QueryInterface(u, &IID_IViewObject, (void **)&v))) return DV_E_NOIVIEWOBJECT; RECTL q = { r->left, r->top, r->right, r->bottom }; HRESULT h = IViewObject_Draw(v, a, -1, NULL, NULL, NULL, dc, &q, NULL, NULL, 0); IViewObject_Release(v); return h; }
EXPORT HRESULT WINAPI OleCreate(REFCLSID c, REFIID i, DWORD r, LPFORMATETC f, LPOLECLIENTSITE s, LPSTORAGE g, LPVOID *o) { UNUSED(c); UNUSED(i); UNUSED(r); UNUSED(f); UNUSED(s); UNUSED(g); if (o) *o = NULL; return REGDB_E_CLASSNOTREG; }
EXPORT HRESULT WINAPI OleCreateFromFile(REFCLSID c, LPCOLESTR n, REFIID i, DWORD r, LPFORMATETC f, LPOLECLIENTSITE s, LPSTORAGE g, LPVOID *o) { UNUSED(c); UNUSED(n); UNUSED(i); UNUSED(r); UNUSED(f); UNUSED(s); UNUSED(g); if (o) *o = NULL; return REGDB_E_CLASSNOTREG; }
EXPORT HRESULT WINAPI OleCreateFromData(LPDATAOBJECT d, REFIID i, DWORD r, LPFORMATETC f, LPOLECLIENTSITE s, LPSTORAGE g, LPVOID *o) { UNUSED(d); UNUSED(i); UNUSED(r); UNUSED(f); UNUSED(s); UNUSED(g); if (o) *o = NULL; return REGDB_E_CLASSNOTREG; }
EXPORT HRESULT WINAPI OleCreateLinkFromData(LPDATAOBJECT d, REFIID i, DWORD r, LPFORMATETC f, LPOLECLIENTSITE s, LPSTORAGE g, LPVOID *o) { return OleCreateFromData(d, i, r, f, s, g, o); }
EXPORT HRESULT WINAPI OleCreateStaticFromData(LPDATAOBJECT d, REFIID i, DWORD r, LPFORMATETC f, LPOLECLIENTSITE s, LPSTORAGE g, LPVOID *o) { return OleCreateFromData(d, i, r, f, s, g, o); }
EXPORT HRESULT WINAPI OleQueryCreateFromData(LPDATAOBJECT d) { UNUSED(d); return S_FALSE; }
EXPORT HRESULT WINAPI OleQueryLinkFromData(LPDATAOBJECT d) { UNUSED(d); return S_FALSE; }
EXPORT HRESULT WINAPI OleRegGetMiscStatus(REFCLSID c, DWORD a, DWORD *s) { UNUSED(c); UNUSED(a); if (s) *s = 0; return REGDB_E_CLASSNOTREG; }
EXPORT HRESULT WINAPI OleRegGetUserType(REFCLSID c, DWORD f, LPOLESTR *o) { UNUSED(c); UNUSED(f); if (o) *o = NULL; return REGDB_E_CLASSNOTREG; }
EXPORT HRESULT WINAPI OleRegEnumVerbs(REFCLSID c, LPENUMOLEVERB *o) { UNUSED(c); if (o) *o = NULL; return OLEOBJ_E_NOVERBS; }
EXPORT HRESULT WINAPI CreateDataAdviseHolder(LPDATAADVISEHOLDER *o) { if (o) *o = NULL; return E_NOTIMPL; }
EXPORT HRESULT WINAPI CreateOleAdviseHolder(LPOLEADVISEHOLDER *o) { if (o) *o = NULL; return E_NOTIMPL; }
EXPORT HRESULT WINAPI CreateDataCache(LPUNKNOWN u, REFCLSID c, REFIID i, LPVOID *o) { UNUSED(u); UNUSED(c); UNUSED(i); if (o) *o = NULL; return E_NOTIMPL; }
EXPORT HOLEMENU WINAPI OleCreateMenuDescriptor(HMENU m, LPOLEMENUGROUPWIDTHS w) { UNUSED(m); UNUSED(w); return NULL; }
EXPORT HRESULT WINAPI OleDestroyMenuDescriptor(HOLEMENU m) { UNUSED(m); return S_OK; }
EXPORT HRESULT WINAPI OleSetMenuDescriptor(HOLEMENU m, HWND a, HWND b, LPOLEINPLACEFRAME f, LPOLEINPLACEACTIVEOBJECT o) { UNUSED(m); UNUSED(a); UNUSED(b); UNUSED(f); UNUSED(o); return S_OK; }
EXPORT HRESULT WINAPI OleTranslateAccelerator(LPOLEINPLACEFRAME f, LPOLEINPLACEFRAMEINFO i, LPMSG m) { UNUSED(f); UNUSED(i); UNUSED(m); return S_FALSE; }
EXPORT WINBOOL WINAPI IsAccelerator(HACCEL h, int n, LPMSG m, WORD *c) { UNUSED(h); UNUSED(n); UNUSED(m); if (c) *c = 0; return FALSE; }
EXPORT HGLOBAL WINAPI OleGetIconOfClass(REFCLSID c, LPOLESTR l, WINBOOL u) { UNUSED(c); UNUSED(l); UNUSED(u); return NULL; }
EXPORT HGLOBAL WINAPI OleGetIconOfFile(LPOLESTR p, WINBOOL u) { UNUSED(p); UNUSED(u); return NULL; }
EXPORT WINBOOL WINAPI CoFileTimeToDosDateTime(FILETIME *f, LPWORD d, LPWORD t) { return FileTimeToDosDateTime(f, d, t); }
EXPORT HRESULT WINAPI DllGetClassObject(REFCLSID c, REFIID i, LPVOID *o) { UNUSED(c); UNUSED(i); if (o) *o = NULL; return CLASS_E_CLASSNOTAVAILABLE; }
EXPORT HRESULT WINAPI DllCanUnloadNow(void) { return S_FALSE; }

BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID r) { UNUSED(r); if (why == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(h); return TRUE; }

/* a macro in today's headers, a function for programs that ask for it by name */
#undef IsEqualGUID
EXPORT BOOL WINAPI IsEqualGUID(REFGUID a, REFGUID b) { return !memcmp(a, b, sizeof *a); }
