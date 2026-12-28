/* SPDX-License-Identifier: EUPL-1.2 */
/* comdlg32.dll: the dialogs that programs share; here what they have in common, and the small ones */
#include "dlg.h"
#include <initguid.h>

HINSTANCE self;
DWORD last_error;
int px(int n) { static int d; if (!d) { HDC s = GetDC(NULL); d = GetDeviceCaps(s, LOGPIXELSX); ReleaseDC(NULL, s); } return MulDiv(n, d, 96); }
HFONT dialog_font(void) { static HFONT f; if (!f) { NONCLIENTMETRICSW n = { .cbSize = sizeof n }; SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof n, &n, 0); f = CreateFontIndirectW(&n.lfMessageFont); } return f; }
INT_PTR run_dialog(HWND owner, DLGPROC p, void *arg, DWORD style)
{
	INITCOMMONCONTROLSEX i = { sizeof i, ICC_WIN95_CLASSES };
	struct { DLGTEMPLATE t; WORD menu, cls, title; } d = { .t = { .style = WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME | style, .dwExtendedStyle = WS_EX_CONTROLPARENT, .cx = 100, .cy = 50 } };
	InitCommonControlsEx(&i);
	return DialogBoxIndirectParamW(self, &d.t, owner, p, (LPARAM)arg);
}
HWND add(HWND p, const WCHAR *cls, const WCHAR *text, DWORD style, int id, int x, int y, int w, int h)
{
	DWORD ex = !_wcsicmp(cls, L"Edit") || !_wcsicmp(cls, L"ListBox") || !_wcsicmp(cls, WC_LISTVIEWW) ? WS_EX_CLIENTEDGE : 0;
	HWND c = CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style, x, y, w, h, p, (HMENU)(ULONG_PTR)(UINT)id, self, NULL);
	SendMessageW(c, WM_SETFONT, (WPARAM)dialog_font(), 0);
	return c;
}
void center(HWND h, int w, int hh)
{
	RECT r = { 0, 0, w, hh }, o, a;
	HWND p = GetWindow(h, GW_OWNER);
	AdjustWindowRectEx(&r, (DWORD)GetWindowLongPtrW(h, GWL_STYLE), FALSE, (DWORD)GetWindowLongPtrW(h, GWL_EXSTYLE));
	w = r.right - r.left; hh = r.bottom - r.top;
	SystemParametersInfoW(SPI_GETWORKAREA, 0, &a, 0);
	if (!p || !IsWindowVisible(p) || IsIconic(p) || !GetWindowRect(p, &o)) o = a;
	int x = (o.left + o.right - w) / 2, y = (o.top + o.bottom - hh) / 2;
	x = max((int)a.left, min(x, (int)a.right - w)); y = max((int)a.top, min(y, (int)a.bottom - hh));
	SetWindowPos(h, NULL, x, y, w, hh, SWP_NOZORDER | SWP_NOACTIVATE);
}
WCHAR *text_of(HWND h)
{
	int n = GetWindowTextLengthW(h);
	WCHAR *b = mem_get(((SIZE_T)n + 1) * sizeof *b);
	if (b) { *b = 0; GetWindowTextW(h, b, n + 1); }
	return b;
}
void ansi_fit(char *o, int max, const WCHAR *s)
{
	if (!o || max <= 0) return;
	int n = (int)wcslen(s), k = 0;
	while (n && (k = WideCharToMultiByte(CP_ACP, 0, s, n, NULL, 0, NULL, NULL)) > max - 1) n -= n > 1 && IS_LOW_SURROGATE(s[n - 1]) ? 2 : 1;
	k = n ? WideCharToMultiByte(CP_ACP, 0, s, n, o, max - 1, NULL, NULL) : 0;
	o[k] = 0;
}
EXPORT DWORD WINAPI CommDlgExtendedError(void) { return last_error; }
EXPORT short WINAPI GetFileTitleW(LPCWSTR p, LPWSTR o, WORD n)
{
	if (!p || !*p) return -1;
	SIZE_T k = wcslen(p);
	if (p[k - 1] == '\\' || p[k - 1] == '/' || p[k - 1] == ':' || wcspbrk(p, L"*?")) return -1;
	const WCHAR *s = p;
	for (const WCHAR *q = p; *q; q++) if (*q == '\\' || *q == '/' || *q == ':') s = q + 1;
	k = wcslen(s) + 1;
	if (k > n || !o) return (short)k;
	wcs_copy(o, s, n);
	return 0;
}
EXPORT short WINAPI GetFileTitleA(LPCSTR p, LPSTR o, WORD n) { AUTOFREE WCHAR *w = wide_of(CP_ACP, p, -1); WCHAR b[MAX_PATH]; short r = GetFileTitleW(w, b, COUNT(b)); if (r) return r; int k = WideCharToMultiByte(CP_ACP, 0, b, -1, NULL, 0, NULL, NULL); if (k > n) return (short)k; WideCharToMultiByte(CP_ACP, 0, b, -1, o, n, NULL, NULL); return 0; }

/* there is no printer to print on */
static BOOL no_printer(HWND o, BOOL quiet) { last_error = PDERR_NODEFAULTPRN; if (!quiet) MessageBoxW(o, L"No printer is installed.", L"Print", MB_OK | MB_ICONWARNING); return FALSE; }
EXPORT BOOL WINAPI PrintDlgW(LPPRINTDLGW p) { if (!p || p->lStructSize != sizeof *p) { last_error = CDERR_STRUCTSIZE; return FALSE; } return no_printer(p->hwndOwner, (p->Flags & (PD_NOWARNING | PD_RETURNDEFAULT)) != 0); }
EXPORT BOOL WINAPI PrintDlgA(LPPRINTDLGA p) { return PrintDlgW((LPPRINTDLGW)p); }
EXPORT HRESULT WINAPI PrintDlgExW(LPPRINTDLGEXW p) { if (!p || p->lStructSize != sizeof *p) return E_INVALIDARG; no_printer(p->hwndOwner, (p->Flags & (PD_NOWARNING | PD_RETURNDEFAULT)) != 0); return E_FAIL; }
EXPORT HRESULT WINAPI PrintDlgExA(LPPRINTDLGEXA p) { return PrintDlgExW((LPPRINTDLGEXW)p); }
EXPORT BOOL WINAPI PageSetupDlgW(LPPAGESETUPDLGW p) { if (!p || p->lStructSize != sizeof *p) { last_error = CDERR_STRUCTSIZE; return FALSE; } return no_printer(p->hwndOwner, (p->Flags & (PSD_NOWARNING | PSD_RETURNDEFAULT)) != 0); }
EXPORT BOOL WINAPI PageSetupDlgA(LPPAGESETUPDLGA p) { return PageSetupDlgW((LPPAGESETUPDLGW)p); }

BOOL WINAPI DllMain(HINSTANCE i, DWORD why, LPVOID r) { UNUSED(r); if (why == DLL_PROCESS_ATTACH) self = i; return TRUE; }
