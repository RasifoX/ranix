/* SPDX-License-Identifier: EUPL-1.2 */
/* class.c: memory, GUIDs, and from a class number to an object */
#include "com.h"

/* ---- memory: that of the process heap ------------------------------------------------------------------------------------ */

EXPORT LPVOID WINAPI CoTaskMemAlloc(SIZE_T n) { return HeapAlloc(GetProcessHeap(), 0, n); }
EXPORT LPVOID WINAPI CoTaskMemRealloc(LPVOID p, SIZE_T n)
{
	if (!p) return CoTaskMemAlloc(n);
	if (!n) { HeapFree(GetProcessHeap(), 0, p); return NULL; }
	return HeapReAlloc(GetProcessHeap(), 0, p, n);
}
EXPORT void WINAPI CoTaskMemFree(LPVOID p) { if (p) HeapFree(GetProcessHeap(), 0, p); }

static HRESULT WINAPI m_query(IMalloc *t, REFIID i, void **o) { *o = NULL; return SAME(i, &IID_IUnknown) || SAME(i, &IID_IMalloc) ? got(o, t) : E_NOINTERFACE; }
static ULONG WINAPI m_ref(IMalloc *t) { UNUSED(t); return 2; }
static void *WINAPI m_alloc(IMalloc *t, SIZE_T n) { UNUSED(t); return CoTaskMemAlloc(n); }
static void *WINAPI m_realloc(IMalloc *t, void *p, SIZE_T n) { UNUSED(t); return CoTaskMemRealloc(p, n); }
static void WINAPI m_free(IMalloc *t, void *p) { UNUSED(t); CoTaskMemFree(p); }
static SIZE_T WINAPI m_size(IMalloc *t, void *p) { UNUSED(t); return p ? HeapSize(GetProcessHeap(), 0, p) : (SIZE_T)-1; }
static int WINAPI m_mine(IMalloc *t, void *p) { UNUSED(t); return p ? HeapValidate(GetProcessHeap(), 0, p) : -1; }
static void WINAPI m_shrink(IMalloc *t) { UNUSED(t); }
static IMallocVtbl m_table = { m_query, m_ref, m_ref, m_alloc, m_realloc, m_free, m_size, m_mine, m_shrink };
static IMalloc the_malloc = { &m_table };
EXPORT HRESULT WINAPI CoGetMalloc(DWORD c, LPMALLOC *o) { UNUSED(c); if (!o) return E_INVALIDARG; *o = &the_malloc; return S_OK; }
EXPORT HRESULT WINAPI CoRegisterMallocSpy(LPMALLOCSPY s) { UNUSED(s); return E_NOTIMPL; }
EXPORT HRESULT WINAPI CoRevokeMallocSpy(void) { return CO_E_OBJNOTREG; }

/* ---- GUIDs ----------------------------------------------------------------------------------------------------------------- */

NTDLL BOOLEAN NTAPI RtxRandom(PVOID, SIZE_T);
EXPORT HRESULT WINAPI CoCreateGuid(GUID *g)
{
	if (!g) return E_INVALIDARG;
	if (!RtxRandom(g, sizeof *g)) return E_FAIL;
	g->Data3 = (g->Data3 & 0x0fff) | 0x4000;                /* a random one, RFC 4122 */
	g->Data4[0] = (g->Data4[0] & 0x3f) | 0x80;
	return S_OK;
}
EXPORT int WINAPI StringFromGUID2(REFGUID g, LPOLESTR s, int n)
{
	static const WCHAR hex[] = L"0123456789ABCDEF";
	BYTE b[16];
	int k = 0;
	if (n < 39 || !s) return 0;
	b[0] = (BYTE)(g->Data1 >> 24); b[1] = (BYTE)(g->Data1 >> 16); b[2] = (BYTE)(g->Data1 >> 8); b[3] = (BYTE)g->Data1;
	b[4] = (BYTE)(g->Data2 >> 8); b[5] = (BYTE)g->Data2; b[6] = (BYTE)(g->Data3 >> 8); b[7] = (BYTE)g->Data3;
	memcpy(b + 8, g->Data4, 8);
	s[k++] = '{';
	for (int i = 0; i < 16; i++) { if (i == 4 || i == 6 || i == 8 || i == 10) s[k++] = '-'; s[k++] = hex[b[i] >> 4]; s[k++] = hex[b[i] & 15]; }
	s[k++] = '}';
	s[k] = 0;
	return 39;
}
static HRESULT string_of(REFGUID g, LPOLESTR *s) { if (!s) return E_INVALIDARG; *s = CoTaskMemAlloc(39 * 2); if (!*s) return E_OUTOFMEMORY; StringFromGUID2(g, *s, 39); return S_OK; }
EXPORT HRESULT WINAPI StringFromCLSID(REFCLSID g, LPOLESTR *s) { return string_of(g, s); }
EXPORT HRESULT WINAPI StringFromIID(REFIID g, LPOLESTR *s) { return string_of(g, s); }
static BOOL parse(const WCHAR *s, GUID *g)
{
	BYTE b[16];
	if (*s++ != '{') return FALSE;
	for (int i = 0; i < 16; i++) {
		if ((i == 4 || i == 6 || i == 8 || i == 10) && *s++ != '-') return FALSE;
		int v = 0;
		for (int k = 0; k < 2; k++, s++) {
			int d = *s >= '0' && *s <= '9' ? *s - '0' : (*s | 32) >= 'a' && (*s | 32) <= 'f' ? (*s | 32) - 'a' + 10 : -1;
			if (d < 0) return FALSE;
			v = v * 16 + d;
		}
		b[i] = (BYTE)v;
	}
	if (s[0] != '}' || s[1]) return FALSE;
	g->Data1 = (DWORD)b[0] << 24 | (DWORD)b[1] << 16 | (DWORD)b[2] << 8 | b[3];
	g->Data2 = (WORD)(b[4] << 8 | b[5]);
	g->Data3 = (WORD)(b[6] << 8 | b[7]);
	memcpy(g->Data4, b + 8, 8);
	return TRUE;
}
EXPORT HRESULT WINAPI IIDFromString(LPCOLESTR s, IID *g)
{
	if (!s) { memset(g, 0, sizeof *g); return S_OK; }
	if (parse(s, g)) return S_OK;
	memset(g, 0, sizeof *g);
	return E_INVALIDARG;
}

/* ---- the registry, once advapi32 is there -------------------------------------------------------------------------------- */

static LONG (WINAPI *reg_open)(HKEY, LPCWSTR, DWORD, REGSAM, PHKEY);
static LONG (WINAPI *reg_value)(HKEY, LPCWSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
static LONG (WINAPI *reg_close)(HKEY);
static BOOL reg_ready(void)
{
	static int state;
	if (!state) {
		HMODULE m = LoadLibraryW(L"advapi32.dll");
		if (m) { reg_open = (void *)GetProcAddress(m, "RegOpenKeyExW"); reg_value = (void *)GetProcAddress(m, "RegQueryValueExW"); reg_close = (void *)GetProcAddress(m, "RegCloseKey"); }
		state = reg_open && reg_value && reg_close ? 1 : -1;
	}
	return state > 0;
}
/* the unnamed value of a key below HKEY_CLASSES_ROOT */
static BOOL reg_text(const WCHAR *key, const WCHAR *name, WCHAR *out, int n)
{
	HKEY k;
	DWORD type, z = (DWORD)(n - 1) * 2;
	if (!reg_ready() || reg_open(HKEY_CLASSES_ROOT, key, 0, KEY_READ, &k)) return FALSE;
	BOOL ok = !reg_value(k, name, NULL, &type, (BYTE *)out, &z) && (type == REG_SZ || type == REG_EXPAND_SZ);
	reg_close(k);
	if (!ok) return FALSE;
	out[z / 2] = 0;
	if (type == REG_EXPAND_SZ) { WCHAR t[MAX_PATH]; DWORD l = ExpandEnvironmentStringsW(out, t, COUNT(t)); if (l && l <= COUNT(t)) wcs_copy(out, t, (SIZE_T)n); }
	return *out != 0;
}
HRESULT class_from_registry(const CLSID *c, WCHAR *path, int n)
{
	WCHAR key[80] = L"CLSID\\";
	StringFromGUID2(c, key + 6, 39);
	wcscat(key, L"\\InprocServer32");
	return reg_text(key, NULL, path, n) ? S_OK : REGDB_E_CLASSNOTREG;
}

EXPORT HRESULT WINAPI CLSIDFromProgID(LPCOLESTR s, LPCLSID g)
{
	WCHAR key[300], v[64];
	if (!s || !g) return E_INVALIDARG;
	memset(g, 0, sizeof *g);
	wcs_copy(key, s, 256);
	wcscat(key, L"\\CLSID");
	return reg_text(key, NULL, v, COUNT(v)) && parse(v, g) ? S_OK : CO_E_CLASSSTRING;
}
EXPORT HRESULT WINAPI CLSIDFromProgIDEx(LPCOLESTR s, LPCLSID g) { return CLSIDFromProgID(s, g); }
EXPORT HRESULT WINAPI CLSIDFromString(LPCOLESTR s, LPCLSID g)
{
	if (!g) return E_INVALIDARG;
	if (!s) { memset(g, 0, sizeof *g); return S_OK; }
	if (parse(s, g)) return S_OK;
	return *s == '{' ? (memset(g, 0, sizeof *g), CO_E_CLASSSTRING) : CLSIDFromProgID(s, g);
}
EXPORT HRESULT WINAPI ProgIDFromCLSID(REFCLSID g, LPOLESTR *o)
{
	WCHAR key[80] = L"CLSID\\", v[256];
	if (!o) return E_INVALIDARG;
	*o = NULL;
	StringFromGUID2(g, key + 6, 39);
	wcscat(key, L"\\ProgID");
	if (!reg_text(key, NULL, v, COUNT(v))) return REGDB_E_CLASSNOTREG;
	*o = CoTaskMemAlloc((wcslen(v) + 1) * 2);
	if (!*o) return E_OUTOFMEMORY;
	wcscpy(*o, v);
	return S_OK;
}
EXPORT HRESULT WINAPI CoGetTreatAsClass(REFCLSID a, LPCLSID b) { if (!b) return E_INVALIDARG; *b = *a; return S_FALSE; }
EXPORT HRESULT WINAPI CoTreatAsClass(REFCLSID a, REFCLSID b) { UNUSED(a); UNUSED(b); return REGDB_E_CLASSNOTREG; }
EXPORT HRESULT WINAPI CoGetPSClsid(REFIID i, CLSID *c) { UNUSED(i); if (c) memset(c, 0, sizeof *c); return REGDB_E_IIDNOTREG; }
EXPORT HRESULT WINAPI CoRegisterPSClsid(REFIID i, REFCLSID c) { UNUSED(i); UNUSED(c); return S_OK; }

/* ---- classes ----------------------------------------------------------------------------------------------------------------- */

/* what the DLLs of this system bring: here instead of in the registry, which may still be empty */
static const struct { GUID c; const WCHAR *dll; } own[] = {
	{ { 0xbcde0395, 0xe52f, 0x467c, { 0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e } }, L"mmdevapi.dll" },        /* MMDeviceEnumerator */
	{ { 0x25e609e4, 0xb259, 0x11cf, { 0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 } }, L"dinput8.dll" },         /* DirectInput8 */
	{ { 0x25e609e5, 0xb259, 0x11cf, { 0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 } }, L"dinput8.dll" },
	{ { 0x25e609e0, 0xb259, 0x11cf, { 0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 } }, L"dinput.dll" },          /* DirectInput */
	{ { 0x47d4d946, 0x62e8, 0x11cf, { 0x93, 0xbc, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 } }, L"dsound.dll" },          /* DirectSound */
	{ { 0x3901cc3f, 0x84b5, 0x4fa4, { 0xba, 0x35, 0xaa, 0x81, 0x72, 0xb8, 0xa0, 0x9b } }, L"dsound.dll" },          /* DirectSound8 */
	{ { 0xb0210780, 0x89cd, 0x11d0, { 0xaf, 0x08, 0x00, 0xa0, 0xc9, 0x25, 0xcd, 0x16 } }, L"dsound.dll" },          /* DirectSoundCapture */
	{ { 0xe4bcac13, 0x7f99, 0x4908, { 0x9a, 0x8e, 0x74, 0xe3, 0xbf, 0x24, 0xb6, 0xe1 } }, L"dsound.dll" },          /* DirectSoundCapture8 */
	{ { 0xcacaf262, 0x9370, 0x4615, { 0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a } }, L"windowscodecs.dll" },   /* WICImagingFactory */
	{ { 0x317d06e8, 0x5f24, 0x433d, { 0xbd, 0xf7, 0x79, 0xce, 0x68, 0xd8, 0xab, 0xc2 } }, L"windowscodecs.dll" },   /* WICImagingFactory2 */
	{ { 0xdc1c5a9c, 0xe88a, 0x4dde, { 0xa5, 0xa1, 0x60, 0xf8, 0x2a, 0x20, 0xae, 0xf7 } }, L"comdlg32.dll" },        /* FileOpenDialog */
	{ { 0xc0b4e2f3, 0xba21, 0x4773, { 0x8d, 0xba, 0x33, 0x5e, 0xc9, 0x46, 0xeb, 0x8b } }, L"comdlg32.dll" },        /* FileSaveDialog */
	{ { 0x56fdf344, 0xfd6d, 0x11d0, { 0x95, 0x8a, 0x00, 0x60, 0x97, 0xc9, 0xa0, 0x90 } }, L"shell32.dll" },         /* TaskbarList */
	{ { 0x00021401, 0x0000, 0x0000, { 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46 } }, L"shell32.dll" },         /* ShellLink */
	{ { 0x00021400, 0x0000, 0x0000, { 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46 } }, L"shell32.dll" },         /* ShellDesktop */
	{ { 0x4df0c730, 0xdf9d, 0x4ae3, { 0x91, 0x53, 0xaa, 0x6b, 0x82, 0xe9, 0x79, 0x5a } }, L"shell32.dll" },         /* KnownFolderManager */
	{ { 0x4657278a, 0x411b, 0x11d2, { 0x83, 0x9a, 0x00, 0xc0, 0x4f, 0xd9, 0x18, 0xd0 } }, L"shell32.dll" },         /* DragDropHelper */
	{ { 0x77f10cf0, 0x3db5, 0x4966, { 0xb5, 0x20, 0xb7, 0xc5, 0x4f, 0xd3, 0x5e, 0xd6 } }, L"shell32.dll" },         /* DestinationList */
};

/* classes the program offers itself */
struct offer { struct offer *next; CLSID c; IUnknown *u; DWORD ctx, flags, cookie; };
static struct offer *offers;
static DWORD cookies = 1;
static SRWLOCK lock = SRWLOCK_INIT;

EXPORT HRESULT WINAPI CoRegisterClassObject(REFCLSID c, LPUNKNOWN u, DWORD ctx, DWORD flags, LPDWORD cookie)
{
	struct offer *o;
	if (!u || !cookie) return E_INVALIDARG;
	*cookie = 0;
	if (!(o = mem_get(sizeof *o))) return E_OUTOFMEMORY;
	IUnknown_AddRef(u);
	*o = (struct offer){ NULL, *c, u, ctx, flags, 0 };
	AcquireSRWLockExclusive(&lock);
	o->cookie = cookies++;
	o->next = offers;
	offers = o;
	ReleaseSRWLockExclusive(&lock);
	*cookie = o->cookie;
	return S_OK;
}
EXPORT HRESULT WINAPI CoRevokeClassObject(DWORD cookie)
{
	struct offer *o = NULL;
	AcquireSRWLockExclusive(&lock);
	for (struct offer **p = &offers; *p; p = &(*p)->next) if ((*p)->cookie == cookie) { o = *p; *p = o->next; break; }
	ReleaseSRWLockExclusive(&lock);
	if (!o) return E_INVALIDARG;
	IUnknown_Release(o->u);
	mem_put(o);
	return S_OK;
}
EXPORT HRESULT WINAPI CoSuspendClassObjects(void) { return S_OK; }
EXPORT HRESULT WINAPI CoResumeClassObjects(void) { return S_OK; }
static LONG server_refs;
EXPORT ULONG WINAPI CoAddRefServerProcess(void) { return (ULONG)InterlockedIncrement(&server_refs); }
EXPORT ULONG WINAPI CoReleaseServerProcess(void) { return (ULONG)InterlockedDecrement(&server_refs); }

HRESULT git_class(REFIID, void **);

EXPORT HRESULT WINAPI CoGetClassObject(REFCLSID c, DWORD ctx, LPVOID server, REFIID iid, LPVOID *out)
{
	WCHAR path[MAX_PATH] = { 0 };
	IUnknown *u = NULL;
	UNUSED(server);
	if (!out) return E_INVALIDARG;
	*out = NULL;
	AcquireSRWLockShared(&lock);
	for (struct offer *o = offers; o && !u; o = o->next) if (SAME(&o->c, c) && o->ctx & ctx) { u = o->u; IUnknown_AddRef(u); }
	ReleaseSRWLockShared(&lock);
	if (u) { HRESULT r = IUnknown_QueryInterface(u, iid, out); IUnknown_Release(u); return r; }
	if (SAME(c, &CLSID_StdGlobalInterfaceTable)) return git_class(iid, out);
	if (!(ctx & CLSCTX_INPROC)) return REGDB_E_CLASSNOTREG;
	if (FAILED(class_from_registry(c, path, COUNT(path)))) for (int i = 0; i < COUNT(own); i++) if (SAME(&own[i].c, c)) { wcs_copy(path, own[i].dll, COUNT(path)); break; }
	if (!*path) {
		WCHAR s[40];
		StringFromGUID2(c, s, 40);
		RtxLog("CoGetClassObject: no class %S", s);
		return REGDB_E_CLASSNOTREG;
	}
	HMODULE m = LoadLibraryExW(path, NULL, wcschr(path, '\\') ? LOAD_WITH_ALTERED_SEARCH_PATH : 0);
	if (!m) return HRESULT_FROM_WIN32(GetLastError());
	HRESULT (WINAPI *f)(REFCLSID, REFIID, void **) = (void *)GetProcAddress(m, "DllGetClassObject");
	if (!f) { FreeLibrary(m); return CO_E_ERRORINDLL; }
	return f(c, iid, out);
}

EXPORT HRESULT WINAPI CoCreateInstance(REFCLSID c, LPUNKNOWN outer, DWORD ctx, REFIID iid, LPVOID *out)
{
	IClassFactory *f = NULL;
	APTTYPE a;
	APTTYPEQUALIFIER q;
	if (!out) return E_POINTER;
	*out = NULL;
	if (CoGetApartmentType(&a, &q) == CO_E_NOTINITIALIZED) return CO_E_NOTINITIALIZED;
	HRESULT r = CoGetClassObject(c, ctx, NULL, &IID_IClassFactory, (void **)&f);
	if (FAILED(r)) return r;
	r = IClassFactory_CreateInstance(f, outer, iid, out);
	IClassFactory_Release(f);
	return r;
}
EXPORT HRESULT WINAPI CoCreateInstanceEx(REFCLSID c, IUnknown *outer, DWORD ctx, COSERVERINFO *s, DWORD n, MULTI_QI *q)
{
	IUnknown *u = NULL;
	DWORD ok = 0;
	UNUSED(s);
	if (!n || !q) return E_INVALIDARG;
	HRESULT r = CoCreateInstance(c, outer, ctx, &IID_IUnknown, (void **)&u);
	for (DWORD i = 0; i < n; i++) { q[i].pItf = NULL; q[i].hr = FAILED(r) ? r : IUnknown_QueryInterface(u, q[i].pIID, (void **)&q[i].pItf); if (SUCCEEDED(q[i].hr)) ok++; }
	if (u) IUnknown_Release(u);
	return FAILED(r) ? r : ok == n ? S_OK : ok ? CO_S_NOTALLINTERFACES : E_NOINTERFACE;
}
EXPORT HRESULT WINAPI CoCreateInstanceFromApp(REFCLSID c, IUnknown *outer, DWORD ctx, PVOID r, DWORD n, MULTI_QI *q) { return CoCreateInstanceEx(c, outer, ctx, r, n, q); }
EXPORT HRESULT WINAPI CoGetInstanceFromFile(COSERVERINFO *s, CLSID *c, IUnknown *o, DWORD x, DWORD m, OLECHAR *n, DWORD k, MULTI_QI *q) { UNUSED(s); UNUSED(c); UNUSED(o); UNUSED(x); UNUSED(m); UNUSED(n); UNUSED(k); UNUSED(q); return E_NOTIMPL; }
EXPORT HRESULT WINAPI DllGetClassObject(REFCLSID c, REFIID i, LPVOID *o) { return SAME(c, &CLSID_StdGlobalInterfaceTable) ? git_class(i, o) : CLASS_E_CLASSNOTAVAILABLE; }
EXPORT HRESULT WINAPI DllCanUnloadNow(void) { return S_FALSE; }

EXPORT void WINAPI CoFreeUnusedLibraries(void) { }
EXPORT void WINAPI CoFreeUnusedLibrariesEx(DWORD ms, DWORD r) { UNUSED(ms); UNUSED(r); }
EXPORT void WINAPI CoFreeAllLibraries(void) { }
EXPORT HINSTANCE WINAPI CoLoadLibrary(LPOLESTR n, WINBOOL a) { UNUSED(a); return LoadLibraryExW(n, NULL, LOAD_WITH_ALTERED_SEARCH_PATH); }
EXPORT void WINAPI CoFreeLibrary(HINSTANCE h) { FreeLibrary(h); }
EXPORT DWORD WINAPI CoBuildVersion(void) { return 23 << 16 | 639; }
EXPORT WINBOOL WINAPI CoIsOle1Class(REFCLSID c) { UNUSED(c); return FALSE; }
EXPORT HRESULT WINAPI CoFileTimeNow(FILETIME *t) { GetSystemTimeAsFileTime(t); return S_OK; }
EXPORT HRESULT WINAPI CoAllowSetForegroundWindow(IUnknown *u, LPVOID r) { UNUSED(u); UNUSED(r); return S_OK; }
EXPORT HRESULT WINAPI CoAllowUnmarshalerCLSID(REFCLSID c) { UNUSED(c); return S_OK; }
EXPORT HRESULT WINAPI CoRegisterActivationFilter(IUnknown *f) { UNUSED(f); return S_OK; }
EXPORT HRESULT WINAPI CoRegisterSurrogate(LPSURROGATE s) { UNUSED(s); return S_OK; }

/* ---- values with a type ------------------------------------------------------------------------------------------------------- */

void *bstr_block(BSTR b) { return (BYTE *)b - 8; }

static void one_clear(VARTYPE t, void *p)
{
	void **v = p;
	switch (t) {
	case VT_LPSTR: case VT_LPWSTR: case VT_CLSID: CoTaskMemFree(*v); break;
	case VT_BSTR: if (*v) CoTaskMemFree(bstr_block(*v)); break;
	case VT_UNKNOWN: case VT_DISPATCH: case VT_STREAM: case VT_STORAGE: case VT_STREAMED_OBJECT: case VT_STORED_OBJECT: if (*v) IUnknown_Release((IUnknown *)*v); break;
	case VT_BLOB: case VT_BLOB_OBJECT: CoTaskMemFree(((BLOB *)p)->pBlobData); break;
	case VT_CF: if (*v) { CoTaskMemFree(((CLIPDATA *)*v)->pClipData); CoTaskMemFree(*v); } break;
	case VT_VARIANT: PropVariantClear(p); break;
	}
}
static UINT size_of(VARTYPE t)
{
	switch (t) {
	case VT_I1: case VT_UI1: return 1;
	case VT_I2: case VT_UI2: case VT_BOOL: return 2;
	case VT_I4: case VT_UI4: case VT_R4: case VT_ERROR: case VT_INT: case VT_UINT: return 4;
	case VT_CLSID: return 16;
	case VT_VARIANT: return sizeof(PROPVARIANT);
	case VT_BLOB: case VT_BLOB_OBJECT: return sizeof(BLOB);
	}
	return 8;
}
EXPORT HRESULT WINAPI PropVariantClear(PROPVARIANT *v)
{
	if (!v) return S_OK;
	VARTYPE t = v->vt;
	if (t & VT_VECTOR) {
		CAUB *a = &v->caub;
		if (a->pElems) for (ULONG i = 0; i < a->cElems; i++) if ((t & VT_TYPEMASK) != VT_CLSID) one_clear(t & VT_TYPEMASK, a->pElems + (SIZE_T)i * size_of(t & VT_TYPEMASK));
		CoTaskMemFree(a->pElems);
	} else if (!(t & (VT_ARRAY | VT_BYREF)) && t != VT_VARIANT) one_clear(t, &v->pszVal);
	else if (t & VT_ARRAY) {
		HRESULT (WINAPI *f)(void *) = (void *)GetProcAddress(LoadLibraryW(L"oleaut32.dll"), "SafeArrayDestroy");
		if (f) f(v->parray);
	}
	memset(v, 0, sizeof *v);
	return S_OK;
}
static HRESULT copy_block(void **d, const void *s, SIZE_T n) { *d = NULL; if (!s) return S_OK; if (!(*d = CoTaskMemAlloc(n ? n : 1))) return E_OUTOFMEMORY; memcpy(*d, s, n); return S_OK; }
static HRESULT one_copy(VARTYPE t, void *d, const void *s)
{
	void *const *v = s;
	switch (t) {
	case VT_LPSTR: return copy_block(d, *v, *v ? strlen(*v) + 1 : 0);
	case VT_LPWSTR: return copy_block(d, *v, *v ? (wcslen(*v) + 1) * 2 : 0);
	case VT_CLSID: return copy_block(d, *v, 16);
	case VT_BSTR: { void *n = NULL; if (*v) { DWORD z = ((DWORD *)*v)[-1]; n = CoTaskMemAlloc((SIZE_T)z + 10); if (!n) return E_OUTOFMEMORY; memcpy(n, bstr_block(*v), (SIZE_T)z + 10); n = (BYTE *)n + 8; } *(void **)d = n; return S_OK; }
	case VT_UNKNOWN: case VT_DISPATCH: case VT_STREAM: case VT_STORAGE: case VT_STREAMED_OBJECT: case VT_STORED_OBJECT: *(void **)d = *v; if (*v) IUnknown_AddRef((IUnknown *)*v); return S_OK;
	case VT_BLOB: case VT_BLOB_OBJECT: ((BLOB *)d)->cbSize = ((const BLOB *)s)->cbSize; return copy_block((void **)&((BLOB *)d)->pBlobData, ((const BLOB *)s)->pBlobData, ((const BLOB *)s)->cbSize);
	case VT_VARIANT: return PropVariantCopy(d, s);
	}
	memcpy(d, s, size_of(t));
	return S_OK;
}
EXPORT HRESULT WINAPI PropVariantCopy(PROPVARIANT *d, const PROPVARIANT *s)
{
	HRESULT r = S_OK;
	if (!d || !s) return E_INVALIDARG;
	VARTYPE t = s->vt;
	*d = *s;
	if (t & VT_VECTOR) {
		UINT z = size_of(t & VT_TYPEMASK);
		d->caub.pElems = mem_get((SIZE_T)s->caub.cElems * z + 1);
		if (!d->caub.pElems) { memset(d, 0, sizeof *d); return E_OUTOFMEMORY; }
		for (ULONG i = 0; i < s->caub.cElems && SUCCEEDED(r); i++) if ((t & VT_TYPEMASK) == VT_CLSID) memcpy(d->caub.pElems + (SIZE_T)i * z, s->caub.pElems + (SIZE_T)i * z, z); else r = one_copy(t & VT_TYPEMASK, d->caub.pElems + (SIZE_T)i * z, s->caub.pElems + (SIZE_T)i * z);
	} else if (!(t & (VT_ARRAY | VT_BYREF))) r = one_copy(t, &d->pszVal, &s->pszVal);
	if (FAILED(r)) memset(d, 0, sizeof *d);
	return r;
}
EXPORT HRESULT WINAPI FreePropVariantArray(ULONG n, PROPVARIANT *v) { for (ULONG i = 0; i < n; i++) PropVariantClear(&v[i]); return S_OK; }
