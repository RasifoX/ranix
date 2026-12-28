/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * imm32.dll: input methods. Letters that take several keys are put together by
 * the desktop's input method and come as finished text (WM_CHAR), so there is
 * no composition for a program to show; contexts exist and keep what is set.
 */
#include "nt.h"
#include <imm.h>
#include "guidll.h"

struct ctx { DWORD magic; BOOL open, dflt; DWORD conv, sent; COMPOSITIONFORM comp; CANDIDATEFORM cand[4]; LOGFONTW font; POINT status; };
#define MAGIC 0x434d4952
static DWORD slot;
static const WCHAR prop[] = L"RxImmContext";
#define NOCTX ((HANDLE)1)                       /* the window has none */

static struct ctx *get(HIMC h) { struct ctx *c = (struct ctx *)h; if (!c || c == (void *)NOCTX || c->magic != MAGIC) { SetLastError(ERROR_INVALID_HANDLE); return NULL; } return c; }
static HIMC dflt(void)
{
	struct ctx *c = TlsGetValue(slot);
	if (!c) { c = (struct ctx *)ImmCreateContext(); if (c) { c->dflt = TRUE; TlsSetValue(slot, c); } }
	return (HIMC)c;
}

EXPORT HIMC WINAPI ImmCreateContext(void) { struct ctx *c = mem_get(sizeof *c); if (c) { c->magic = MAGIC; for (int i = 0; i < 4; i++) c->cand[i].dwIndex = (DWORD)-1; } return (HIMC)c; }
EXPORT WINBOOL WINAPI ImmDestroyContext(HIMC h) { struct ctx *c = get(h); if (!c || c->dflt) return FALSE; c->magic = 0; mem_put(c); return TRUE; }
EXPORT HIMC WINAPI ImmGetContext(HWND w)
{
	if (!IsWindow(w)) return NULL;
	HANDLE p = GetPropW(w, prop);
	return p == NOCTX ? NULL : p ? (HIMC)p : dflt();
}
EXPORT WINBOOL WINAPI ImmReleaseContext(HWND w, HIMC h) { UNUSED(w); UNUSED(h); return TRUE; }
EXPORT HIMC WINAPI ImmAssociateContext(HWND w, HIMC h)
{
	if (!IsWindow(w)) return NULL;
	HIMC o = ImmGetContext(w);
	if (!h) SetPropW(w, prop, NOCTX); else if (h == dflt()) RemovePropW(w, prop); else SetPropW(w, prop, (HANDLE)h);
	return o;
}
static BOOL CALLBACK each(HWND w, LPARAM h) { ImmAssociateContext(w, (HIMC)h); return TRUE; }
EXPORT WINBOOL WINAPI ImmAssociateContextEx(HWND w, HIMC h, DWORD f)
{
	if (!IsWindow(w)) return FALSE;
	if (f & IACE_DEFAULT) { RemovePropW(w, prop); return TRUE; }
	if (f & IACE_IGNORENOCONTEXT && GetPropW(w, prop) == NOCTX) return TRUE;
	ImmAssociateContext(w, h);
	if (f & IACE_CHILDREN) EnumChildWindows(w, each, (LPARAM)h);
	return TRUE;
}

EXPORT LONG WINAPI ImmGetCompositionStringW(HIMC h, DWORD i, LPVOID b, DWORD n) { UNUSED(i); UNUSED(b); UNUSED(n); return get(h) ? 0 : IMM_ERROR_NODATA; }
EXPORT LONG WINAPI ImmGetCompositionStringA(HIMC h, DWORD i, LPVOID b, DWORD n) { return ImmGetCompositionStringW(h, i, b, n); }
EXPORT WINBOOL WINAPI ImmSetCompositionStringW(HIMC h, DWORD i, LPVOID c, DWORD n, LPVOID r, DWORD m) { UNUSED(i); UNUSED(c); UNUSED(n); UNUSED(r); UNUSED(m); return get(h) != NULL; }
EXPORT WINBOOL WINAPI ImmSetCompositionStringA(HIMC h, DWORD i, LPVOID c, DWORD n, LPVOID r, DWORD m) { return ImmSetCompositionStringW(h, i, c, n, r, m); }
EXPORT DWORD WINAPI ImmGetCandidateListCountW(HIMC h, LPDWORD n) { UNUSED(h); if (n) *n = 0; return 0; }
EXPORT DWORD WINAPI ImmGetCandidateListCountA(HIMC h, LPDWORD n) { return ImmGetCandidateListCountW(h, n); }
EXPORT DWORD WINAPI ImmGetCandidateListW(HIMC h, DWORD i, LPCANDIDATELIST l, DWORD n) { UNUSED(h); UNUSED(i); UNUSED(l); UNUSED(n); return 0; }
EXPORT DWORD WINAPI ImmGetCandidateListA(HIMC h, DWORD i, LPCANDIDATELIST l, DWORD n) { return ImmGetCandidateListW(h, i, l, n); }
EXPORT DWORD WINAPI ImmGetGuideLineW(HIMC h, DWORD i, LPWSTR b, DWORD n) { UNUSED(h); UNUSED(i); UNUSED(b); UNUSED(n); return 0; }
EXPORT DWORD WINAPI ImmGetGuideLineA(HIMC h, DWORD i, LPSTR b, DWORD n) { UNUSED(h); UNUSED(i); UNUSED(b); UNUSED(n); return 0; }
EXPORT WINBOOL WINAPI ImmNotifyIME(HIMC h, DWORD a, DWORD i, DWORD v) { UNUSED(a); UNUSED(i); UNUSED(v); return get(h) != NULL; }

EXPORT WINBOOL WINAPI ImmGetOpenStatus(HIMC h) { const struct ctx *c = get(h); return c && c->open; }
EXPORT WINBOOL WINAPI ImmSetOpenStatus(HIMC h, WINBOOL on) { struct ctx *c = get(h); if (!c) return FALSE; c->open = on; return TRUE; }
EXPORT WINBOOL WINAPI ImmGetConversionStatus(HIMC h, LPDWORD a, LPDWORD b) { const struct ctx *c = get(h); if (!c) return FALSE; if (a) *a = c->conv; if (b) *b = c->sent; return TRUE; }
EXPORT WINBOOL WINAPI ImmSetConversionStatus(HIMC h, DWORD a, DWORD b) { struct ctx *c = get(h); if (!c) return FALSE; c->conv = a; c->sent = b; return TRUE; }
EXPORT WINBOOL WINAPI ImmGetStatusWindowPos(HIMC h, LPPOINT p) { const struct ctx *c = get(h); if (!c || !p) return FALSE; *p = c->status; return TRUE; }
EXPORT WINBOOL WINAPI ImmSetStatusWindowPos(HIMC h, LPPOINT p) { struct ctx *c = get(h); if (!c || !p) return FALSE; c->status = *p; return TRUE; }
EXPORT WINBOOL WINAPI ImmGetCompositionWindow(HIMC h, LPCOMPOSITIONFORM f) { const struct ctx *c = get(h); if (!c || !f) return FALSE; *f = c->comp; return TRUE; }
EXPORT WINBOOL WINAPI ImmSetCompositionWindow(HIMC h, LPCOMPOSITIONFORM f) { struct ctx *c = get(h); if (!c || !f) return FALSE; c->comp = *f; return TRUE; }
EXPORT WINBOOL WINAPI ImmGetCandidateWindow(HIMC h, DWORD i, LPCANDIDATEFORM f) { const struct ctx *c = get(h); if (!c || !f || i > 3 || c->cand[i].dwIndex == (DWORD)-1) return FALSE; *f = c->cand[i]; return TRUE; }
EXPORT WINBOOL WINAPI ImmSetCandidateWindow(HIMC h, LPCANDIDATEFORM f) { struct ctx *c = get(h); if (!c || !f || f->dwIndex > 3) return FALSE; c->cand[f->dwIndex] = *f; return TRUE; }
EXPORT WINBOOL WINAPI ImmGetCompositionFontW(HIMC h, LPLOGFONTW f) { const struct ctx *c = get(h); if (!c || !f) return FALSE; *f = c->font; return TRUE; }
EXPORT WINBOOL WINAPI ImmSetCompositionFontW(HIMC h, LPLOGFONTW f) { struct ctx *c = get(h); if (!c || !f) return FALSE; c->font = *f; return TRUE; }
EXPORT WINBOOL WINAPI ImmGetCompositionFontA(HIMC h, LPLOGFONTA f) { const struct ctx *c = get(h); if (!c || !f) return FALSE; memcpy(f, &c->font, offsetof(LOGFONTA, lfFaceName)); WideCharToMultiByte(CP_ACP, 0, c->font.lfFaceName, -1, f->lfFaceName, LF_FACESIZE, NULL, NULL); return TRUE; }
EXPORT WINBOOL WINAPI ImmSetCompositionFontA(HIMC h, LPLOGFONTA f) { struct ctx *c = get(h); if (!c || !f) return FALSE; memcpy(&c->font, f, offsetof(LOGFONTA, lfFaceName)); MultiByteToWideChar(CP_ACP, 0, f->lfFaceName, -1, c->font.lfFaceName, LF_FACESIZE); return TRUE; }

static LRESULT CALLBACK ime_proc(HWND w, UINT m, WPARAM a, LPARAM b) { return m == WM_IME_CONTROL ? 0 : DefWindowProcW(w, m, a, b); }
static DWORD wslot;
EXPORT HWND WINAPI ImmGetDefaultIMEWnd(HWND w)
{
	/* programs send it messages: every thread with windows has one */
	if (w && GetWindowThreadProcessId(w, NULL) != GetCurrentThreadId()) return NULL;
	HWND h = TlsGetValue(wslot);
	if (h && IsWindow(h)) return h;
	WNDCLASSW c = { .lpfnWndProc = ime_proc, .hInstance = GetModuleHandleW(L"imm32.dll"), .lpszClassName = L"IME" };
	RegisterClassW(&c);
	h = CreateWindowExW(0, L"IME", L"Default IME", WS_POPUP | WS_DISABLED, 0, 0, 0, 0, HWND_MESSAGE, NULL, c.hInstance, NULL);
	TlsSetValue(wslot, h);
	return h;
}
EXPORT WINBOOL WINAPI ImmIsIME(HKL k) { UNUSED(k); return FALSE; }
EXPORT WINBOOL WINAPI ImmIsUIMessageW(HWND w, UINT m, WPARAM a, LPARAM b) { UNUSED(w); UNUSED(a); UNUSED(b); return m >= WM_IME_STARTCOMPOSITION && m <= WM_IME_KEYLAST; }
EXPORT WINBOOL WINAPI ImmIsUIMessageA(HWND w, UINT m, WPARAM a, LPARAM b) { return ImmIsUIMessageW(w, m, a, b); }
EXPORT UINT WINAPI ImmGetVirtualKey(HWND w) { UNUSED(w); return VK_PROCESSKEY; }
EXPORT DWORD WINAPI ImmGetProperty(HKL k, DWORD i) { UNUSED(k); return i == IGP_GETIMEVERSION ? IMEVER_0400 : 0; }
EXPORT UINT WINAPI ImmGetDescriptionW(HKL k, LPWSTR b, UINT n) { UNUSED(k); if (b && n) *b = 0; return 0; }
EXPORT UINT WINAPI ImmGetDescriptionA(HKL k, LPSTR b, UINT n) { UNUSED(k); if (b && n) *b = 0; return 0; }
EXPORT UINT WINAPI ImmGetIMEFileNameW(HKL k, LPWSTR b, UINT n) { UNUSED(k); if (b && n) *b = 0; return 0; }
EXPORT UINT WINAPI ImmGetIMEFileNameA(HKL k, LPSTR b, UINT n) { UNUSED(k); if (b && n) *b = 0; return 0; }
EXPORT HKL WINAPI ImmInstallIMEW(LPCWSTR f, LPCWSTR t) { UNUSED(f); UNUSED(t); return NULL; }
EXPORT HKL WINAPI ImmInstallIMEA(LPCSTR f, LPCSTR t) { UNUSED(f); UNUSED(t); return NULL; }
EXPORT WINBOOL WINAPI ImmConfigureIMEW(HKL k, HWND w, DWORD m, LPVOID p) { UNUSED(k); UNUSED(w); UNUSED(m); UNUSED(p); return FALSE; }
EXPORT WINBOOL WINAPI ImmConfigureIMEA(HKL k, HWND w, DWORD m, LPVOID p) { UNUSED(k); UNUSED(w); UNUSED(m); UNUSED(p); return FALSE; }
EXPORT LRESULT WINAPI ImmEscapeW(HKL k, HIMC h, UINT e, LPVOID p) { UNUSED(k); UNUSED(h); UNUSED(e); UNUSED(p); return 0; }
EXPORT LRESULT WINAPI ImmEscapeA(HKL k, HIMC h, UINT e, LPVOID p) { UNUSED(k); UNUSED(h); UNUSED(e); UNUSED(p); return 0; }
EXPORT DWORD WINAPI ImmGetConversionListW(HKL k, HIMC h, LPCWSTR s, LPCANDIDATELIST l, DWORD n, UINT f) { UNUSED(k); UNUSED(h); UNUSED(s); UNUSED(l); UNUSED(n); UNUSED(f); return 0; }
EXPORT DWORD WINAPI ImmGetConversionListA(HKL k, HIMC h, LPCSTR s, LPCANDIDATELIST l, DWORD n, UINT f) { UNUSED(k); UNUSED(h); UNUSED(s); UNUSED(l); UNUSED(n); UNUSED(f); return 0; }
EXPORT WINBOOL WINAPI ImmSimulateHotKey(HWND w, DWORD k) { UNUSED(w); UNUSED(k); return FALSE; }
EXPORT WINBOOL WINAPI ImmDisableIME(DWORD t) { UNUSED(t); return TRUE; }
EXPORT WINBOOL WINAPI ImmDisableTextFrameService(DWORD t) { UNUSED(t); return TRUE; }
EXPORT WINBOOL WINAPI ImmDisableLegacyIME(void) { return TRUE; }
EXPORT WINBOOL WINAPI ImmRegisterWordW(HKL k, LPCWSTR a, DWORD s, LPCWSTR b) { UNUSED(k); UNUSED(a); UNUSED(s); UNUSED(b); return FALSE; }
EXPORT WINBOOL WINAPI ImmRegisterWordA(HKL k, LPCSTR a, DWORD s, LPCSTR b) { UNUSED(k); UNUSED(a); UNUSED(s); UNUSED(b); return FALSE; }
EXPORT DWORD WINAPI ImmGetImeMenuItemsW(HIMC h, DWORD f, DWORD t, LPIMEMENUITEMINFOW a, LPIMEMENUITEMINFOW b, DWORD n) { UNUSED(h); UNUSED(f); UNUSED(t); UNUSED(a); UNUSED(b); UNUSED(n); return 0; }

BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID r)
{
	UNUSED(h); UNUSED(r);
	if (why == DLL_PROCESS_ATTACH) { slot = TlsAlloc(); wslot = TlsAlloc(); }
	else if (why == DLL_THREAD_DETACH) mem_put(TlsGetValue(slot));
	return TRUE;
}
