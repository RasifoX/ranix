/* SPDX-License-Identifier: EUPL-1.2 */
/* dwmapi.dll: the desktop puts windows together by itself; programs ask about it and hint at looks */
#define _DWMAPI_
#include "nt.h"
#include <dwmapi.h>
#include "guidll.h"

static BOOL plain(HWND h) { return !IsWindow(h); }
EXPORT HRESULT WINAPI DwmIsCompositionEnabled(WINBOOL *o) { if (!o) return E_INVALIDARG; *o = TRUE; return S_OK; }
EXPORT HRESULT WINAPI DwmEnableComposition(UINT a) { UNUSED(a); return S_OK; }
EXPORT HRESULT WINAPI DwmEnableMMCSS(WINBOOL a) { UNUSED(a); return S_OK; }
EXPORT HRESULT WINAPI DwmExtendFrameIntoClientArea(HWND h, const MARGINS *m) { return plain(h) ? E_HANDLE : m ? S_OK : E_INVALIDARG; }
EXPORT HRESULT WINAPI DwmEnableBlurBehindWindow(HWND h, const DWM_BLURBEHIND *b) { return plain(h) ? E_HANDLE : b ? S_OK : E_INVALIDARG; }
EXPORT HRESULT WINAPI DwmSetWindowAttribute(HWND h, DWORD a, LPCVOID v, DWORD n)
{
	/* light or dark title bars, round corners and the like: hints the desktop's own window manager decides about */
	if (plain(h)) return E_HANDLE;
	return !v || !n || a == DWMWA_NCRENDERING_ENABLED || a == DWMWA_CAPTION_BUTTON_BOUNDS || a == DWMWA_EXTENDED_FRAME_BOUNDS ? E_INVALIDARG : S_OK;
}
EXPORT HRESULT WINAPI DwmGetWindowAttribute(HWND h, DWORD a, PVOID v, DWORD n)
{
	if (plain(h)) return E_HANDLE;
	if (!v) return E_INVALIDARG;
	switch (a) {
	case DWMWA_NCRENDERING_ENABLED: if (n < sizeof(BOOL)) return E_INVALIDARG; *(BOOL *)v = TRUE; return S_OK;
	case DWMWA_EXTENDED_FRAME_BOUNDS: {
		RECT r;
		if (n < sizeof r) return E_INVALIDARG;
		GetWindowRect(h, &r);
		/* without the invisible edges of a window that can be sized */
		if (!(GetWindowLongW(h, GWL_STYLE) & (WS_MAXIMIZE | WS_CHILD)) && GetWindowLongW(h, GWL_STYLE) & WS_THICKFRAME) { r.left += 7; r.right -= 7; r.bottom -= 7; }
		*(RECT *)v = r;
		return S_OK;
	}
	case DWMWA_CAPTION_BUTTON_BOUNDS: {
		RECT r;
		if (n < sizeof r) return E_INVALIDARG;
		GetWindowRect(h, &r);
		*(RECT *)v = (RECT){ r.right - r.left - 146, 1, r.right - r.left - 8, 31 };
		return S_OK;
	}
	case DWMWA_CLOAKED: if (n < sizeof(DWORD)) return E_INVALIDARG; *(DWORD *)v = 0; return S_OK;
	}
	return E_INVALIDARG;
}
EXPORT HRESULT WINAPI DwmInvalidateIconicBitmaps(HWND h) { return plain(h) ? E_INVALIDARG : S_OK; }
EXPORT HRESULT WINAPI DwmSetIconicThumbnail(HWND h, HBITMAP b, DWORD f) { UNUSED(b); UNUSED(f); return plain(h) ? E_INVALIDARG : S_OK; }
EXPORT HRESULT WINAPI DwmSetIconicLivePreviewBitmap(HWND h, HBITMAP b, POINT *p, DWORD f) { UNUSED(b); UNUSED(p); UNUSED(f); return plain(h) ? E_INVALIDARG : S_OK; }
EXPORT WINBOOL WINAPI DwmDefWindowProc(HWND h, UINT m, WPARAM w, LPARAM l, LRESULT *r) { UNUSED(h); UNUSED(m); UNUSED(w); UNUSED(l); UNUSED(r); return FALSE; }
EXPORT HRESULT WINAPI DwmGetColorizationColor(DWORD *c, WINBOOL *b) { if (!c || !b) return E_INVALIDARG; *c = 0xc40078d7; *b = FALSE; return S_OK; }
static ULONGLONG period(void)
{
	DEVMODEW d = { .dmSize = sizeof d };
	LARGE_INTEGER f;
	UINT hz = EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &d) && d.dmDisplayFrequency > 1 ? d.dmDisplayFrequency : 60;
	QueryPerformanceFrequency(&f);
	return (ULONGLONG)f.QuadPart / hz;
}
EXPORT HRESULT WINAPI DwmFlush(void)
{
	/* until the next picture: the clock stands in for it */
	LARGE_INTEGER n, f;
	ULONGLONG p = period();
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&n);
	Sleep((DWORD)((p - (ULONGLONG)n.QuadPart % p) * 1000 / (ULONGLONG)f.QuadPart) + 1);
	return S_OK;
}
EXPORT HRESULT WINAPI DwmGetCompositionTimingInfo(HWND h, DWM_TIMING_INFO *t)
{
	LARGE_INTEGER n, f;
	UNUSED(h);
	if (!t || t->cbSize != sizeof *t) return E_INVALIDARG;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&n);
	ULONGLONG p = period();
	memset(t, 0, sizeof *t);
	t->cbSize = sizeof *t;
	t->rateRefresh.uiNumerator = (UINT32)((ULONGLONG)f.QuadPart / p);
	t->rateRefresh.uiDenominator = 1;
	t->rateCompose = t->rateRefresh;
	t->qpcRefreshPeriod = p;
	t->qpcVBlank = (ULONGLONG)n.QuadPart - (ULONGLONG)n.QuadPart % p;
	t->cRefresh = t->cFrame = (ULONGLONG)n.QuadPart / p;
	t->qpcCompose = t->qpcVBlank;
	return S_OK;
}
EXPORT HRESULT WINAPI DwmSetPresentParameters(HWND h, DWM_PRESENT_PARAMETERS *p) { UNUSED(p); return plain(h) ? E_INVALIDARG : S_OK; }
EXPORT HRESULT WINAPI DwmModifyPreviousDxFrameDuration(HWND h, INT n, WINBOOL r) { UNUSED(h); UNUSED(n); UNUSED(r); return S_OK; }
EXPORT HRESULT WINAPI DwmSetDxFrameDuration(HWND h, INT n) { UNUSED(h); UNUSED(n); return S_OK; }
EXPORT HRESULT WINAPI DwmGetTransportAttributes(WINBOOL *a, WINBOOL *b, DWORD *g) { if (a) *a = FALSE; if (b) *b = FALSE; if (g) *g = 0; return S_OK; }
EXPORT HRESULT WINAPI DwmAttachMilContent(HWND h) { UNUSED(h); return E_NOTIMPL; }
EXPORT HRESULT WINAPI DwmDetachMilContent(HWND h) { UNUSED(h); return E_NOTIMPL; }
EXPORT HRESULT WINAPI DwmRegisterThumbnail(HWND d, HWND s, PHTHUMBNAIL o) { UNUSED(d); UNUSED(s); if (o) *o = NULL; return E_NOTIMPL; }
EXPORT HRESULT WINAPI DwmUnregisterThumbnail(HTHUMBNAIL t) { UNUSED(t); return E_INVALIDARG; }
EXPORT HRESULT WINAPI DwmUpdateThumbnailProperties(HTHUMBNAIL t, const DWM_THUMBNAIL_PROPERTIES *p) { UNUSED(t); UNUSED(p); return E_INVALIDARG; }
EXPORT HRESULT WINAPI DwmQueryThumbnailSourceSize(HTHUMBNAIL t, PSIZE s) { UNUSED(t); UNUSED(s); return E_INVALIDARG; }

BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID r) { UNUSED(r); if (why == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(h); return TRUE; }
