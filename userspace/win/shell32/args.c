/* SPDX-License-Identifier: EUPL-1.2 */
/* args.c: a command line as words, dropped files, and the small calls */
#include "shell.h"

/*
 * The documented rules: the program's name ends at the next quote or blank;
 * after it 2n backslashes and a quote are n backslashes and the end or start
 * of a quoted part, 2n + 1 of them are n backslashes and a quote; two quotes
 * inside a quoted part are one.
 */
EXPORT LPWSTR *WINAPI CommandLineToArgvW(LPCWSTR s, int *n)
{
	if (!s || !n) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; }
	WCHAR name[MAX_PATH];
	if (!*s) { GetModuleFileNameW(NULL, name, MAX_PATH); s = name; }
	SIZE_T len = wcslen(s), most = len / 2 + 2, c = 0;
	LPWSTR *v = LocalAlloc(LMEM_FIXED, (most + 1) * sizeof *v + (len + 1) * 2 + 8);
	if (!v) return NULL;
	WCHAR *o = (WCHAR *)(v + most + 1);
	v[c++] = o;
	if (*s == '"') { for (s++; *s && *s != '"'; ) *o++ = *s++; if (*s) s++; }
	else while (*s && *s != ' ' && *s != '\t') *o++ = *s++;
	*o++ = 0;
	for (;;) {
		while (*s == ' ' || *s == '\t') s++;
		if (!*s) break;
		BOOL in = FALSE;
		v[c++] = o;
		while (*s && (in || (*s != ' ' && *s != '\t'))) {
			int b = 0;
			while (*s == '\\') { b++; s++; }
			if (*s != '"') { while (b--) *o++ = '\\'; if (*s && (in || (*s != ' ' && *s != '\t'))) *o++ = *s++; continue; }
			for (int i = 0; i < b / 2; i++) *o++ = '\\';
			s++;
			if (b & 1) *o++ = '"';
			else if (in && *s == '"') { *o++ = '"'; s++; in = FALSE; }
			else in = !in;
		}
		*o++ = 0;
	}
	v[c] = NULL;
	*n = (int)c;
	return v;
}

/* ---- dropped files -------------------------------------------------------------------------------------------------------------- */

EXPORT UINT WINAPI DragQueryFileW(HDROP h, UINT i, LPWSTR b, UINT n)
{
	const DROPFILES *d = GlobalLock(h);
	UINT k = 0, r = 0;
	if (!d) return 0;
	const BYTE *p = (const BYTE *)d + d->pFiles;
	while (d->fWide ? *(const WCHAR *)p : *(const char *)p) {
		SIZE_T l = d->fWide ? (wcslen((const WCHAR *)p) + 1) * 2 : strlen((const char *)p) + 1;
		if (k++ == i) {
			UINT w = d->fWide ? (UINT)(l / 2 - 1) : (UINT)MultiByteToWideChar(CP_ACP, 0, (const char *)p, -1, NULL, 0) - 1;
			if (!b) r = w;
			else if (n) { if (d->fWide) wcs_copy(b, (const WCHAR *)p, n); else { AUTOFREE WCHAR *t = wide_of(CP_ACP, (const char *)p, -1); if (t) wcs_copy(b, t, n); } r = min(w, n - 1); }
			GlobalUnlock(h);
			return r;
		}
		p += l;
	}
	GlobalUnlock(h);
	return i == 0xffffffff ? k : 0;
}
EXPORT UINT WINAPI DragQueryFileA(HDROP h, UINT i, LPSTR b, UINT n)
{
	if (i == 0xffffffff) return DragQueryFileW(h, i, NULL, 0);
	UINT k = DragQueryFileW(h, i, NULL, 0);
	AUTOFREE WCHAR *w = mem_get(((SIZE_T)k + 1) * 2);
	if (!k || !w || !DragQueryFileW(h, i, w, k + 1)) return 0;
	AUTOFREE char *a = ansi_of(CP_ACP, w, -1);
	k = a ? (UINT)strlen(a) : 0;
	if (!b || !n) return k;
	k = min(k, n - 1);
	memcpy(b, a, k);
	b[k] = 0;
	return k;
}
EXPORT WINBOOL WINAPI DragQueryPoint(HDROP h, LPPOINT p) { const DROPFILES *d = GlobalLock(h); if (!d || !p) return FALSE; *p = d->pt; BOOL in = !d->fNC; GlobalUnlock(h); return in; }
EXPORT void WINAPI DragFinish(HDROP h) { GlobalFree(h); }
EXPORT void WINAPI DragAcceptFiles(HWND w, WINBOOL on) { LONG x = GetWindowLongW(w, GWL_EXSTYLE); SetWindowLongW(w, GWL_EXSTYLE, on ? x | WS_EX_ACCEPTFILES : x & ~WS_EX_ACCEPTFILES); }

/* ---- the name the desktop groups windows by ------------------------------------------------------------------------------------- */

static WCHAR *appid;
EXPORT HRESULT WINAPI SetCurrentProcessExplicitAppUserModelID(PCWSTR s) { if (!s || wcslen(s) > 128) return E_INVALIDARG; WCHAR *o = appid; appid = wcs_dup(s); mem_put(o); return S_OK; }
EXPORT HRESULT WINAPI GetCurrentProcessExplicitAppUserModelID(PWSTR *s) { if (!s) return E_INVALIDARG; *s = NULL; if (!appid) return E_FAIL; *s = CoTaskMemAlloc((wcslen(appid) + 1) * 2); if (!*s) return E_OUTOFMEMORY; wcscpy(*s, appid); return S_OK; }

/* ---- bits ---------------------------------------------------------------------------------------------------------------------------- */

EXPORT WINBOOL WINAPI IsUserAnAdmin(void) { return RtxElevated(); }
EXPORT LPVOID WINAPI SHAlloc(SIZE_T n) { return CoTaskMemAlloc(n); }
EXPORT void WINAPI SHFree(LPVOID p) { CoTaskMemFree(p); }
EXPORT HRESULT WINAPI SHGetMalloc(LPMALLOC *o) { return CoGetMalloc(1, o); }
EXPORT UINT_PTR WINAPI SHAppBarMessage(DWORD m, PAPPBARDATA d) { if (m == ABM_GETTASKBARPOS && d) { RECT w; SystemParametersInfoW(SPI_GETWORKAREA, 0, &w, 0); int y = GetSystemMetrics(SM_CYSCREEN); d->uEdge = ABE_BOTTOM; d->rc = (RECT){ 0, w.bottom < y ? w.bottom : y - 1, GetSystemMetrics(SM_CXSCREEN), y }; return TRUE; } return m == ABM_NEW || m == ABM_REMOVE; }
EXPORT HRESULT WINAPI SHQueryUserNotificationState(QUERY_USER_NOTIFICATION_STATE *s) { if (!s) return E_INVALIDARG; *s = QUNS_ACCEPTS_NOTIFICATIONS; return S_OK; }
EXPORT void WINAPI SHChangeNotify(LONG e, UINT f, LPCVOID a, LPCVOID b) { UNUSED(e); UNUSED(f); UNUSED(a); UNUSED(b); }
EXPORT ULONG WINAPI SHChangeNotifyRegister(HWND h, int s, LONG e, UINT m, int n, const SHChangeNotifyEntry *t) { UNUSED(h); UNUSED(s); UNUSED(e); UNUSED(m); UNUSED(n); UNUSED(t); return 1; }
EXPORT WINBOOL WINAPI SHChangeNotifyDeregister(ULONG id) { UNUSED(id); return TRUE; }
EXPORT void WINAPI SHAddToRecentDocs(UINT f, LPCVOID p) { UNUSED(f); UNUSED(p); }
EXPORT HRESULT WINAPI SHQueryRecycleBinW(LPCWSTR p, LPSHQUERYRBINFO i) { UNUSED(p); if (!i) return E_INVALIDARG; i->i64Size = i->i64NumItems = 0; return S_OK; }
EXPORT HRESULT WINAPI SHQueryRecycleBinA(LPCSTR p, LPSHQUERYRBINFO i) { UNUSED(p); return SHQueryRecycleBinW(NULL, i); }
EXPORT HRESULT WINAPI SHEmptyRecycleBinW(HWND h, LPCWSTR p, DWORD f) { UNUSED(h); UNUSED(p); UNUSED(f); return S_OK; }
EXPORT HRESULT WINAPI SHEmptyRecycleBinA(HWND h, LPCSTR p, DWORD f) { UNUSED(h); UNUSED(p); UNUSED(f); return S_OK; }
EXPORT void WINAPI SHGetSettings(SHELLFLAGSTATE *s, DWORD m) { UNUSED(m); memset(s, 0, sizeof *s); s->fShowExtensions = 1; }
EXPORT VOID WINAPI SHGetSetSettings(LPSHELLSTATE s, DWORD m, WINBOOL set) { UNUSED(m); if (!set && s) { memset(s, 0, sizeof *s); s->fShowExtensions = 1; } }
EXPORT HRESULT WINAPI SHSetLocalizedName(PCWSTR p, PCWSTR r, int i) { UNUSED(p); UNUSED(r); UNUSED(i); return S_OK; }
EXPORT HRESULT WINAPI SHLoadInProc(REFCLSID c) { UNUSED(c); return E_NOTIMPL; }
EXPORT HRESULT WINAPI SHGetInstanceExplorer(IUnknown **o) { if (o) *o = NULL; return E_FAIL; }
EXPORT WINBOOL WINAPI RegisterShellHook(HWND h, DWORD f) { UNUSED(h); UNUSED(f); return TRUE; }
EXPORT INT WINAPI ShellAboutW(HWND h, LPCWSTR a, LPCWSTR b, HICON i)
{
	WCHAR t[600], c[256];
	UNUSED(i);
	wcs_copy(c, a ? a : L"", COUNT(c));
	WCHAR *k = wcschr(c, '#');
	if (k) *k++ = 0;
	wcs_copy(t, k ? k : c, 256);
	if (b) { wcscat(t, L"\n\n"); wcs_copy(t + wcslen(t), b, 300); }
	MessageBoxW(h, t, c, MB_OK | MB_ICONINFORMATION);
	return TRUE;
}
EXPORT INT WINAPI ShellAboutA(HWND h, LPCSTR a, LPCSTR b, HICON i) { AUTOFREE WCHAR *x = a ? wide_of(CP_ACP, a, -1) : NULL, *y = b ? wide_of(CP_ACP, b, -1) : NULL; return ShellAboutW(h, x, y, i); }
EXPORT DWORD WINAPI DoEnvironmentSubstW(LPWSTR s, UINT n) { AUTOFREE WCHAR *t = mem_get((SIZE_T)n * 2 + 2); if (!t) return MAKELONG(n, FALSE); DWORD k = ExpandEnvironmentStringsW(s, t, n); if (!k || k > n) return MAKELONG(n, FALSE); wcscpy(s, t); return MAKELONG(k, TRUE); }
EXPORT DWORD WINAPI DoEnvironmentSubstA(LPSTR s, UINT n) { AUTOFREE char *t = mem_get((SIZE_T)n + 1); if (!t) return MAKELONG(n, FALSE); DWORD k = ExpandEnvironmentStringsA(s, t, n); if (!k || k > n) return MAKELONG(n, FALSE); strcpy(s, t); return MAKELONG(k, TRUE); }

/* ---- the area of small pictures at the clock: they are kept, and shown when the desktop has such a place -------------------------- */

EXPORT WINBOOL WINAPI Shell_NotifyIconW(DWORD m, PNOTIFYICONDATAW d) { if (!d) return FALSE; return m <= NIM_SETVERSION && IsWindow(d->hWnd); }
EXPORT WINBOOL WINAPI Shell_NotifyIconA(DWORD m, PNOTIFYICONDATAA d) { if (!d) return FALSE; return m <= NIM_SETVERSION && IsWindow(d->hWnd); }
EXPORT HRESULT WINAPI Shell_NotifyIconGetRect(const NOTIFYICONIDENTIFIER *i, RECT *r) { UNUSED(i); if (r) *r = (RECT){ 0, 0, 0, 0 }; return E_FAIL; }

/* ---- classes ----------------------------------------------------------------------------------------------------------------------------- */

struct maker { IClassFactory i; HRESULT (*make)(REFIID, void **); };
static HRESULT WINAPI c_query(IClassFactory *t, REFIID i, void **o) { *o = NULL; return SAME(i, &IID_IUnknown) || SAME(i, &IID_IClassFactory) ? got(o, t) : E_NOINTERFACE; }
static ULONG WINAPI c_ref(IClassFactory *t) { UNUSED(t); return 2; }
static HRESULT WINAPI c_make(IClassFactory *t, IUnknown *outer, REFIID i, void **o) { if (o) *o = NULL; return outer ? CLASS_E_NOAGGREGATION : ((struct maker *)t)->make(i, o); }
static HRESULT WINAPI c_lock(IClassFactory *t, BOOL on) { UNUSED(t); UNUSED(on); return S_OK; }
static IClassFactoryVtbl c_table = { c_query, c_ref, c_ref, c_make, c_lock };
static struct maker m_taskbar = { { &c_table }, taskbar_new }, m_link = { { &c_table }, link_new }, m_desktop = { { &c_table }, desktop_new }, m_drag = { { &c_table }, draghelper_new }, m_dest = { { &c_table }, destlist_new }, m_folders = { { &c_table }, folders_new };
EXPORT HRESULT WINAPI DllGetClassObject(REFCLSID c, REFIID i, LPVOID *o)
{
	static const GUID taskbar = { 0x56fdf344, 0xfd6d, 0x11d0, { 0x95, 0x8a, 0x00, 0x60, 0x97, 0xc9, 0xa0, 0x90 } }, link = { 0x21401, 0, 0, { 0xc0, 0, 0, 0, 0, 0, 0, 0x46 } }, desk = { 0x21400, 0, 0, { 0xc0, 0, 0, 0, 0, 0, 0, 0x46 } },
		drag = { 0x4657278a, 0x411b, 0x11d2, { 0x83, 0x9a, 0x00, 0xc0, 0x4f, 0xd9, 0x18, 0xd0 } }, dest = { 0x77f10cf0, 0x3db5, 0x4966, { 0xb5, 0x20, 0xb7, 0xc5, 0x4f, 0xd3, 0x5e, 0xd6 } }, known = { 0x4df0c730, 0xdf9d, 0x4ae3, { 0x91, 0x53, 0xaa, 0x6b, 0x82, 0xe9, 0x79, 0x5a } };
	if (!o) return E_INVALIDARG;
	*o = NULL;
	struct maker *m = SAME(c, &taskbar) ? &m_taskbar : SAME(c, &link) ? &m_link : SAME(c, &desk) ? &m_desktop : SAME(c, &drag) ? &m_drag : SAME(c, &dest) ? &m_dest : SAME(c, &known) ? &m_folders : NULL;
	return m ? c_query(&m->i, i, o) : CLASS_E_CLASSNOTAVAILABLE;
}
EXPORT HRESULT WINAPI DllCanUnloadNow(void) { return S_FALSE; }

HINSTANCE self;
BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID r) { UNUSED(r); if (why == DLL_PROCESS_ATTACH) { self = h; DisableThreadLibraryCalls(h); } return TRUE; }
