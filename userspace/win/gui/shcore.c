/* SPDX-License-Identifier: EUPL-1.2 */
/* shcore.dll: how finely screens show things, and small helpers of the shell */
#define _SHCORE_
#define COBJMACROS
#include "nt.h"
#include <objbase.h>
#include <shellscalingapi.h>
#include "guidll.h"

EXPORT HRESULT WINAPI SetProcessDpiAwareness(PROCESS_DPI_AWARENESS a)
{
	static const LONG_PTR ctx[3] = { -1, -2, -3 };
	if (a > PROCESS_PER_MONITOR_DPI_AWARE) return E_INVALIDARG;
	return SetProcessDpiAwarenessContext((DPI_AWARENESS_CONTEXT)ctx[a]) ? S_OK : E_ACCESSDENIED;
}
EXPORT HRESULT WINAPI GetProcessDpiAwareness(HANDLE p, PROCESS_DPI_AWARENESS *o) { UNUSED(p); if (!o) return E_INVALIDARG; int a = GetAwarenessFromDpiAwarenessContext(GetThreadDpiAwarenessContext()); *o = a < 0 ? PROCESS_DPI_UNAWARE : (PROCESS_DPI_AWARENESS)a; return S_OK; }
EXPORT HRESULT WINAPI GetDpiForMonitor(HMONITOR m, MONITOR_DPI_TYPE t, UINT *x, UINT *y) { MONITORINFO i = { .cbSize = sizeof i }; if (t > MDT_RAW_DPI || !x || !y || !GetMonitorInfoW(m, &i)) return E_INVALIDARG; *x = *y = GetDpiForSystem(); return S_OK; }
static DEVICE_SCALE_FACTOR factor(void) { UINT p = GetDpiForSystem() * 100 / 96; static const WORD f[] = { 100, 120, 125, 140, 150, 160, 175, 180, 200, 225, 250, 300, 350, 400, 450, 500 }; int i = 0; while (i < COUNT(f) - 1 && f[i] < p) i++; return (DEVICE_SCALE_FACTOR)f[i]; }
EXPORT HRESULT WINAPI GetScaleFactorForMonitor(HMONITOR m, DEVICE_SCALE_FACTOR *o) { UNUSED(m); if (!o) return E_INVALIDARG; *o = factor(); return S_OK; }
EXPORT DEVICE_SCALE_FACTOR WINAPI GetScaleFactorForDevice(DISPLAY_DEVICE_TYPE t) { UNUSED(t); return factor(); }
EXPORT HRESULT WINAPI RegisterScaleChangeNotifications(DISPLAY_DEVICE_TYPE t, HWND h, UINT m, DWORD *c) { UNUSED(t); UNUSED(h); UNUSED(m); if (!c) return E_INVALIDARG; *c = 1; return S_OK; }
EXPORT HRESULT WINAPI RevokeScaleChangeNotifications(DISPLAY_DEVICE_TYPE t, DWORD c) { UNUSED(t); UNUSED(c); return S_OK; }
EXPORT HRESULT WINAPI RegisterScaleChangeEvent(HANDLE e, DWORD_PTR *c) { UNUSED(e); if (!c) return E_INVALIDARG; *c = 1; return S_OK; }
EXPORT HRESULT WINAPI UnregisterScaleChangeEvent(DWORD_PTR c) { UNUSED(c); return S_OK; }

/* the few functions of ole32 come when they are asked for: most programs only want the numbers above */
static void *ole(const char *n) { return (void *)GetProcAddress(LoadLibraryW(L"combase.dll"), n); }
EXPORT IStream *WINAPI SHCreateMemStream(const BYTE *b, UINT n)
{
	HRESULT (WINAPI *mk)(HGLOBAL, BOOL, IStream **) = ole("CreateStreamOnHGlobal");
	IStream *s = NULL;
	LARGE_INTEGER z = { 0 };
	if (!mk || FAILED(mk(NULL, TRUE, &s))) return NULL;
	if (b && n) { IStream_Write(s, b, n, NULL); IStream_Seek(s, z, STREAM_SEEK_SET, NULL); }
	return s;
}
EXPORT HRESULT WINAPI IStream_Reset(IStream *s) { LARGE_INTEGER z = { 0 }; return IStream_Seek(s, z, STREAM_SEEK_SET, NULL); }
#undef IStream_Read
#undef IStream_Write
EXPORT HRESULT WINAPI IStream_Size(IStream *s, ULARGE_INTEGER *n) { STATSTG t = { 0 }; HRESULT r = s->lpVtbl->Stat(s, &t, STATFLAG_NONAME); if (SUCCEEDED(r)) *n = t.cbSize; return r; }
EXPORT HRESULT WINAPI SHIStream_Read(IStream *s, void *b, ULONG n) __asm__("IStream_Read");
EXPORT HRESULT WINAPI SHIStream_Read(IStream *s, void *b, ULONG n) { ULONG k = 0; HRESULT r = s->lpVtbl->Read(s, b, n, &k); return FAILED(r) ? r : k == n ? S_OK : E_FAIL; }
EXPORT HRESULT WINAPI SHIStream_Write(IStream *s, const void *b, ULONG n) __asm__("IStream_Write");
EXPORT HRESULT WINAPI SHIStream_Write(IStream *s, const void *b, ULONG n) { ULONG k = 0; HRESULT r = s->lpVtbl->Write(s, b, n, &k); return FAILED(r) ? r : k == n ? S_OK : E_FAIL; }

static IUnknown *procref;
EXPORT void WINAPI SetProcessReference(IUnknown *u) { procref = u; }
EXPORT HRESULT WINAPI GetProcessReference(IUnknown **o) { *o = procref; if (!procref) return E_FAIL; IUnknown_AddRef(procref); return S_OK; }
struct start { LPTHREAD_START_ROUTINE f, cb; void *p; HANDLE ready; BOOL com; };
static DWORD WINAPI run(void *a)
{
	struct start s = *(struct start *)a;
	HRESULT (WINAPI *in)(void *, DWORD) = s.com ? ole("CoInitializeEx") : NULL;
	void (WINAPI *un)(void) = s.com ? ole("CoUninitialize") : NULL;
	if (in) in(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
	if (s.cb) s.cb(s.p);
	SetEvent(s.ready);
	DWORD r = s.f(s.p);
	if (un) un();
	return r;
}
EXPORT WINBOOL WINAPI SHCreateThread(LPTHREAD_START_ROUTINE f, void *p, DWORD fl, LPTHREAD_START_ROUTINE cb)
{
	struct start s = { f, cb, p, CreateEventW(NULL, TRUE, FALSE, NULL), (fl & 8) != 0 };
	HANDLE t = s.ready ? CreateThread(NULL, 0, run, &s, 0, NULL) : NULL;
	if (t) { WaitForSingleObject(s.ready, INFINITE); CloseHandle(t); }
	if (s.ready) CloseHandle(s.ready);
	return t != NULL;
}
static void *shell(const char *n) { return (void *)GetProcAddress(LoadLibraryW(L"shell32.dll"), n); }
EXPORT HRESULT WINAPI SetCurrentProcessExplicitAppUserModelID(PCWSTR s) { HRESULT (WINAPI *f)(PCWSTR) = shell("SetCurrentProcessExplicitAppUserModelID"); return f ? f(s) : E_FAIL; }
EXPORT HRESULT WINAPI GetCurrentProcessExplicitAppUserModelID(PWSTR *s) { HRESULT (WINAPI *f)(PWSTR *) = shell("GetCurrentProcessExplicitAppUserModelID"); return f ? f(s) : E_FAIL; }
EXPORT LPWSTR *WINAPI CommandLineToArgvW(LPCWSTR s, int *n) { LPWSTR *(WINAPI *f)(LPCWSTR, int *) = shell("CommandLineToArgvW"); return f ? f(s, n) : NULL; }
EXPORT WINBOOL WINAPI IsOS(DWORD o) { return o == 1 || o == 7 || o == 8 || o == 18 || o == 20 || o == 21; }

BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID r) { UNUSED(r); if (why == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(h); return TRUE; }
