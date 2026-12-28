/* SPDX-License-Identifier: EUPL-1.2 */
/* sys.c: sizes, settings, monitors, display modes, dots per inch */
#include "user.h"
#include "names.h"

rx_monitor mons[16];
int nmons;
static int realdpi = 96;
static int aware = -1;                          /* DPI_AWARENESS of the process; -1 = not looked yet */

/* ---- dots per inch --------------------------------------------------------------------------------------- */

/* what the manifest inside the program says about it */
static int manifest_aware(void)
{
	HMODULE m = GetModuleHandleW(NULL);
	HRSRC r = FindResourceW(m, MAKEINTRESOURCEW(1), (LPCWSTR)RT_MANIFEST);
	const char *p = r ? LockResource(LoadResource(m, r)) : NULL;
	if (!p) return 0;
	DWORD n = SizeofResource(m, r);
	AUTOFREE char *s = mem_get(n + 1);
	if (!s) return 0;
	for (DWORD i = 0; i < n; i++) s[i] = p[i] >= 'A' && p[i] <= 'Z' ? p[i] | 32 : p[i] ? p[i] : ' ';
	const char *a = strstr(s, "dpiawareness"), *b;
	if (a && (b = strchr(a, '>'))) return strstr(b, "permonitor") ? 2 : strstr(b, "system") ? 1 : 0;
	a = strstr(s, "dpiaware");
	if (!a || !(b = strchr(a, '>'))) return 0;
	for (b++; *b == ' ' || *b == '\r' || *b == '\n' || *b == '\t'; b++) ;
	return !strncmp(b, "true/pm", 7) || !strncmp(b, "per monitor", 11) ? 2 : !strncmp(b, "true", 4) ? 1 : 0;
}
static int awareness(void) { if (aware < 0) aware = manifest_aware(); return aware; }
/* a program that knows nothing of it counts in 96 */
int dpi_now(void)
{
	if (!drv) desk_open();
	return awareness() ? realdpi : 96;
}

#define CTX(a) ((DPI_AWARENESS_CONTEXT)(LONG_PTR)-((a) + 1))            /* -1 unaware, -2 system, -3 per monitor, -4 the second kind */
static int ctx_aware(DPI_AWARENESS_CONTEXT c) { LONG_PTR v = (LONG_PTR)c; return v == -1 || v == -5 ? 0 : v == -2 ? 1 : v == -3 || v == -4 ? 2 : -1; }
static DPI_AWARENESS_CONTEXT procctx;

EXPORT UINT WINAPI GetDpiForSystem(void) { return dpi_now(); }
EXPORT UINT WINAPI GetDpiForWindow(HWND h) { return wnd_get(h) ? dpi_now() : 0; }
EXPORT UINT WINAPI GetSystemDpiForProcess(HANDLE p) { UNUSED(p); return dpi_now(); }
EXPORT WINBOOL WINAPI IsProcessDPIAware(void) { return awareness() != 0; }
EXPORT WINBOOL WINAPI SetProcessDPIAware(void) { if (!aware || aware < 0) { aware = 1; screen_changed(FALSE); } return TRUE; }
EXPORT WINBOOL WINAPI SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT c)
{
	int a = ctx_aware(c);
	if (a < 0) return fail(ERROR_INVALID_PARAMETER);
	if (procctx) return fail(ERROR_ACCESS_DENIED);
	procctx = c;
	aware = a;
	screen_changed(FALSE);
	return TRUE;
}
EXPORT WINBOOL WINAPI SetProcessDpiAwarenessInternal(int a) { if (a < 0 || a > 2) return fail(ERROR_INVALID_PARAMETER); aware = a; screen_changed(FALSE); return TRUE; }
EXPORT WINBOOL WINAPI GetProcessDpiAwarenessInternal(HANDLE p, int *a) { UNUSED(p); if (a) *a = awareness(); return TRUE; }
EXPORT DPI_AWARENESS_CONTEXT WINAPI GetThreadDpiAwarenessContext(void) { return procctx ? procctx : CTX(awareness()); }
EXPORT DPI_AWARENESS_CONTEXT WINAPI SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT c)
{
	DPI_AWARENESS_CONTEXT old = GetThreadDpiAwarenessContext();
	return ctx_aware(c) < 0 ? NULL : old;
}
EXPORT DPI_AWARENESS_CONTEXT WINAPI GetWindowDpiAwarenessContext(HWND h) { return wnd_get(h) ? GetThreadDpiAwarenessContext() : NULL; }
EXPORT DPI_AWARENESS_CONTEXT WINAPI GetDpiAwarenessContextForProcess(HANDLE p) { UNUSED(p); return GetThreadDpiAwarenessContext(); }
EXPORT int WINAPI GetAwarenessFromDpiAwarenessContext(DPI_AWARENESS_CONTEXT c) { return ctx_aware(c); }
EXPORT UINT WINAPI GetDpiFromDpiAwarenessContext(DPI_AWARENESS_CONTEXT c) { int a = ctx_aware(c); return a == 0 ? 96 : a == 1 ? (UINT)realdpi : 0; }
EXPORT WINBOOL WINAPI AreDpiAwarenessContextsEqual(DPI_AWARENESS_CONTEXT a, DPI_AWARENESS_CONTEXT b) { return a == b && ctx_aware(a) >= 0; }
EXPORT WINBOOL WINAPI IsValidDpiAwarenessContext(DPI_AWARENESS_CONTEXT c) { return ctx_aware(c) >= 0; }
EXPORT WINBOOL WINAPI EnableNonClientDpiScaling(HWND h) { return wnd_get(h) != NULL; }
EXPORT WINBOOL WINAPI SetDialogDpiChangeBehavior(HWND h, DIALOG_DPI_CHANGE_BEHAVIORS m, DIALOG_DPI_CHANGE_BEHAVIORS v) { UNUSED(m); UNUSED(v); return wnd_get(h) != NULL; }
EXPORT DIALOG_DPI_CHANGE_BEHAVIORS WINAPI GetDialogDpiChangeBehavior(HWND h) { UNUSED(h); return 0; }
EXPORT WINBOOL WINAPI SetDialogControlDpiChangeBehavior(HWND h, DIALOG_CONTROL_DPI_CHANGE_BEHAVIORS m, DIALOG_CONTROL_DPI_CHANGE_BEHAVIORS v) { UNUSED(m); UNUSED(v); return wnd_get(h) != NULL; }
EXPORT DIALOG_CONTROL_DPI_CHANGE_BEHAVIORS WINAPI GetDialogControlDpiChangeBehavior(HWND h) { UNUSED(h); return 0; }
EXPORT int WINAPI SetThreadDpiHostingBehavior(int v) { UNUSED(v); return 0; }
EXPORT int WINAPI GetThreadDpiHostingBehavior(void) { return 0; }
EXPORT int WINAPI GetWindowDpiHostingBehavior(HWND h) { UNUSED(h); return 0; }

/* ---- monitors ----------------------------------------------------------------------------------------------- */

#define MON(i) ((HMONITOR)(ULONG_PTR)(0x10001 + 2 * (i)))
static int mon_index(HMONITOR m) { int i = (int)((ULONG_PTR)m - 0x10001) / 2; return m && i >= 0 && i < nmons && MON(i) == m ? i : -1; }
static RECT rc_of(const rx_rect *r) { return (RECT){ r->left, r->top, r->right, r->bottom }; }

RECT screen_rect(void)
{
	RECT all = { 0, 0, 0, 0 };
	if (!nmons) screen_changed(FALSE);
	for (int i = 0; i < nmons; i++) { RECT r = rc_of(&mons[i].r); rc_or(&all, &r); }
	return all;
}
static int primary(void) { if (!nmons) screen_changed(FALSE); for (int i = 0; i < nmons; i++) if (mons[i].primary) return i; return 0; }
RECT first_monitor(BOOL work) { int i = primary(); return rc_of(work ? &mons[i].work : &mons[i].r); }

void screen_changed(BOOL tell)
{
	rx_monitor m[16];
	int n = 0;
	if (!drv) desk_open();
	if (drv) { n = drv->monitors(m, COUNT(m)); realdpi = drv->dpi(); }
	if (n <= 0) {
		memset(m, 0, sizeof *m);
		m[0] = (rx_monitor){ { 0, 0, 1024, 768 }, { 0, 0, 1024, 768 }, 1, 60000, 270, 203, 32, "none", "" };
		n = 1;
	}
	user_lock();
	BOOL same = n == nmons && !memcmp(m, mons, (SIZE_T)n * sizeof *m);
	memcpy(mons, m, (SIZE_T)n * sizeof *m);
	nmons = n;
	RECT all = screen_rect(), one = first_monitor(FALSE);
	const rx_monitor *p = &mons[primary()];
	if (desktop) desktop->r = desktop->c = all;
	user_unlock();
	GdiRtxScreen(&all, &one, awareness() ? realdpi : 96, p->mmw, p->mmh, (p->hz1000 + 500) / 1000, drv ? drv->capture : NULL);
	if (!tell || same) return;
	user_lock();
	for (struct wnd *w = desktop->child; w; w = w->next) queue_post(w->q, w->h, WM_DISPLAYCHANGE, 32, MAKELPARAM(rc_w(&one), rc_h(&one)));
	user_unlock();
}

EXPORT WINBOOL WINAPI EnumDisplayMonitors(HDC dc, LPCRECT clip, MONITORENUMPROC fn, LPARAM lp)
{
	POINT o = { 0, 0 };
	RECT box;
	if (!nmons) screen_changed(FALSE);
	if (dc) { if (!GdiRtxDCOrigin(dc, &o) || GetClipBox(dc, &box) == ERROR) return FALSE; }
	for (int i = 0; i < nmons; i++) {
		RECT r = rc_of(&mons[i].r), c = clip ? *clip : r;
		if (dc) { r = rc_move(r, -o.x, -o.y); if (!clip) c = r; if (!rc_and(&c, &c, &box)) continue; }
		if (!rc_and(&r, &r, &c)) continue;
		if (!fn(MON(i), dc, &r, lp)) return FALSE;
	}
	return TRUE;
}
EXPORT WINBOOL WINAPI GetMonitorInfoW(HMONITOR h, LPMONITORINFO o)
{
	if (!nmons) screen_changed(FALSE);
	int i = mon_index(h);
	if (i < 0) return fail(ERROR_INVALID_MONITOR_HANDLE);
	if (!o || (o->cbSize != sizeof(MONITORINFO) && o->cbSize != sizeof(MONITORINFOEXW))) return fail(ERROR_INVALID_PARAMETER);
	o->rcMonitor = rc_of(&mons[i].r);
	o->rcWork = rc_of(&mons[i].work);
	o->dwFlags = mons[i].primary ? MONITORINFOF_PRIMARY : 0;
	if (o->cbSize == sizeof(MONITORINFOEXW)) { WCHAR *d = ((MONITORINFOEXW *)o)->szDevice; wcscpy(d, L"\\\\.\\DISPLAY0"); d[11] = (WCHAR)('1' + i); }
	return TRUE;
}
EXPORT WINBOOL WINAPI GetMonitorInfoA(HMONITOR h, LPMONITORINFO o)
{
	MONITORINFOEXW w = { .cbSize = sizeof w };
	if (!o || (o->cbSize != sizeof(MONITORINFO) && o->cbSize != sizeof(MONITORINFOEXA))) return fail(ERROR_INVALID_PARAMETER);
	if (!GetMonitorInfoW(h, (LPMONITORINFO)&w)) return FALSE;
	o->rcMonitor = w.rcMonitor;
	o->rcWork = w.rcWork;
	o->dwFlags = w.dwFlags;
	if (o->cbSize == sizeof(MONITORINFOEXA)) WideCharToMultiByte(CP_ACP, 0, w.szDevice, -1, ((MONITORINFOEXA *)o)->szDevice, CCHDEVICENAME, NULL, NULL);
	return TRUE;
}
EXPORT HMONITOR WINAPI MonitorFromRect(LPCRECT r, DWORD f)
{
	LONGLONG best = 0, dist = -1;
	int at = -1, near_ = -1;
	if (!nmons) screen_changed(FALSE);
	for (int i = 0; i < nmons; i++) {
		RECT m = rc_of(&mons[i].r), c, q = *r;
		if (rc_empty(&q)) { q.right = q.left + 1; q.bottom = q.top + 1; }
		if (rc_and(&c, &m, &q)) { LONGLONG a = (LONGLONG)rc_w(&c) * rc_h(&c); if (a > best) { best = a; at = i; } }
		LONGLONG dx = q.right <= m.left ? m.left - q.right : q.left >= m.right ? q.left - m.right : 0, dy = q.bottom <= m.top ? m.top - q.bottom : q.top >= m.bottom ? q.top - m.bottom : 0, d = dx * dx + dy * dy;
		if (dist < 0 || d < dist) { dist = d; near_ = i; }
	}
	if (at < 0) at = f == MONITOR_DEFAULTTONEAREST ? near_ : f == MONITOR_DEFAULTTOPRIMARY ? primary() : -1;
	return at < 0 ? NULL : MON(at);
}
EXPORT HMONITOR WINAPI MonitorFromPoint(POINT p, DWORD f) { RECT r = { p.x, p.y, p.x + 1, p.y + 1 }; return MonitorFromRect(&r, f); }
EXPORT HMONITOR WINAPI MonitorFromWindow(HWND h, DWORD f)
{
	struct wnd *w = wnd_peek(h);
	if (!w || w == desktop) return f == MONITOR_DEFAULTTONULL ? NULL : MON(primary());
	RECT r = w->style & WS_MINIMIZE && is_top(w) ? w->normal : wnd_screen(w);
	return MonitorFromRect(&r, f);
}

/* ---- display devices and modes ----------------------------------------------------------------------------------- */

static int display_of(const WCHAR *dev)
{
	if (!nmons) screen_changed(FALSE);
	if (!dev) return primary();
	const WCHAR *s = wcsstr(dev, L"DISPLAY");
	if (!s) return -1;
	int n = 0;
	for (s += 7; *s >= '0' && *s <= '9'; s++) n = n * 10 + *s - '0';
	return n >= 1 && n <= nmons ? n - 1 : -1;
}
EXPORT WINBOOL WINAPI EnumDisplayDevicesW(LPCWSTR dev, DWORD n, PDISPLAY_DEVICEW o, DWORD f)
{
	UNUSED(f);
	if (!o) return FALSE;
	DWORD cb = o->cb;
	int i = dev ? display_of(dev) : (int)n;
	if (!nmons) screen_changed(FALSE);
	if (i < 0 || i >= nmons || (dev && n)) return FALSE;
	DISPLAY_DEVICEW d = { .cb = cb };
	wcscpy(d.DeviceName, L"\\\\.\\DISPLAY0");
	d.DeviceName[11] = (WCHAR)('1' + i);
	d.StateFlags = DISPLAY_DEVICE_ATTACHED_TO_DESKTOP | (mons[i].primary && !dev ? DISPLAY_DEVICE_PRIMARY_DEVICE : 0);
	if (dev) {
		wcscat(d.DeviceName, L"\\Monitor0");
		if (mons[i].model[0]) MultiByteToWideChar(CP_UTF8, 0, mons[i].model, -1, d.DeviceString, COUNT(d.DeviceString)); else wcscpy(d.DeviceString, L"Generic PnP Monitor");
		wcscpy(d.DeviceID, L"MONITOR\\RNX0001\\{4d36e96e-e325-11ce-bfc1-08002be10318}\\0001");
	} else { wcscpy(d.DeviceString, L"Ranix Display Adapter"); wcscpy(d.DeviceID, L"PCI\\VEN_0000&DEV_0000"); }
	wcscpy(d.DeviceKey, dev ? L"\\Registry\\Machine\\System\\CurrentControlSet\\Control\\Class\\{4d36e96e-e325-11ce-bfc1-08002be10318}\\0001" : L"\\Registry\\Machine\\System\\CurrentControlSet\\Control\\Video\\{00000000-0000-0000-0000-000000000000}\\0000");
	memcpy(o, &d, min(cb, sizeof d));
	return TRUE;
}
EXPORT WINBOOL WINAPI EnumDisplayDevicesA(LPCSTR dev, DWORD n, PDISPLAY_DEVICEA o, DWORD f)
{
	AUTOFREE WCHAR *w = dev ? wide_of(CP_ACP, dev, -1) : NULL;
	DISPLAY_DEVICEW d = { .cb = sizeof d };
	if (!o || !EnumDisplayDevicesW(w, n, &d, f)) return FALSE;
	DISPLAY_DEVICEA a = { .cb = o->cb, .StateFlags = d.StateFlags };
	WideCharToMultiByte(CP_ACP, 0, d.DeviceName, -1, a.DeviceName, sizeof a.DeviceName, NULL, NULL);
	WideCharToMultiByte(CP_ACP, 0, d.DeviceString, -1, a.DeviceString, sizeof a.DeviceString, NULL, NULL);
	WideCharToMultiByte(CP_ACP, 0, d.DeviceID, -1, a.DeviceID, sizeof a.DeviceID, NULL, NULL);
	WideCharToMultiByte(CP_ACP, 0, d.DeviceKey, -1, a.DeviceKey, sizeof a.DeviceKey, NULL, NULL);
	memcpy(o, &a, min(o->cb, sizeof a));
	return TRUE;
}

/* the modes of a monitor, large ones last, as programs like it */
static int modes_of(int i, rx_mode *m, int max)
{
	int n = drv ? drv->modes(mons[i].name, m, max - 1) : 0;
	rx_mode now_ = { mons[i].r.right - mons[i].r.left, mons[i].r.bottom - mons[i].r.top, mons[i].hz1000 };
	BOOL have = FALSE;
	for (int k = 0; k < n; k++) have |= m[k].w == now_.w && m[k].h == now_.h;
	if (!have) m[n++] = now_;
	for (int a = 1; a < n; a++) for (int b = a; b && (m[b].w < m[b - 1].w || (m[b].w == m[b - 1].w && (m[b].h < m[b - 1].h || (m[b].h == m[b - 1].h && m[b].hz1000 < m[b - 1].hz1000)))); b--) { rx_mode t = m[b]; m[b] = m[b - 1]; m[b - 1] = t; }
	return n;
}
EXPORT WINBOOL WINAPI EnumDisplaySettingsExW(LPCWSTR dev, DWORD n, LPDEVMODEW o, DWORD f)
{
	int i = display_of(dev);
	rx_mode m[256];
	UNUSED(f);
	if (i < 0 || !o) return FALSE;
	if (n == ENUM_CURRENT_SETTINGS || n == ENUM_REGISTRY_SETTINGS) m[0] = (rx_mode){ mons[i].r.right - mons[i].r.left, mons[i].r.bottom - mons[i].r.top, mons[i].hz1000 };
	else { int k = modes_of(i, m, COUNT(m)); if (n >= (DWORD)k) return FALSE; m[0] = m[n]; }
	WORD extra = o->dmDriverExtra;
	memset(o, 0, offsetof(DEVMODEW, dmICMMethod));
	wcscpy(o->dmDeviceName, L"cdd");
	o->dmSpecVersion = o->dmDriverVersion = DM_SPECVERSION;
	o->dmSize = offsetof(DEVMODEW, dmICMMethod);
	o->dmDriverExtra = extra;
	o->dmFields = DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFLAGS | DM_DISPLAYFREQUENCY | DM_POSITION | DM_DISPLAYORIENTATION | DM_DISPLAYFIXEDOUTPUT;
	o->dmBitsPerPel = 32;
	o->dmPelsWidth = (DWORD)m[0].w;
	o->dmPelsHeight = (DWORD)m[0].h;
	o->dmDisplayFrequency = (DWORD)(m[0].hz1000 + 500) / 1000;
	if (!o->dmDisplayFrequency) o->dmDisplayFrequency = 60;
	o->dmPosition.x = mons[i].r.left;
	o->dmPosition.y = mons[i].r.top;
	o->dmLogPixels = (WORD)dpi_now();
	return TRUE;
}
EXPORT WINBOOL WINAPI EnumDisplaySettingsW(LPCWSTR dev, DWORD n, LPDEVMODEW o) { return EnumDisplaySettingsExW(dev, n, o, 0); }

static void mode_narrow(const DEVMODEW *w, DEVMODEA *a)
{
	WORD extra = a->dmDriverExtra;
	memset(a, 0, offsetof(DEVMODEA, dmICMMethod));
	WideCharToMultiByte(CP_ACP, 0, w->dmDeviceName, -1, (char *)a->dmDeviceName, sizeof a->dmDeviceName, NULL, NULL);
	memcpy(&a->dmSpecVersion, &w->dmSpecVersion, offsetof(DEVMODEW, dmFormName) - offsetof(DEVMODEW, dmSpecVersion));
	memcpy(&a->dmLogPixels, &w->dmLogPixels, offsetof(DEVMODEW, dmICMMethod) - offsetof(DEVMODEW, dmLogPixels));
	a->dmSize = offsetof(DEVMODEA, dmICMMethod);
	a->dmDriverExtra = extra;
}
static void mode_widen(const DEVMODEA *a, DEVMODEW *w)
{
	memset(w, 0, sizeof *w);
	memcpy(&w->dmSpecVersion, &a->dmSpecVersion, offsetof(DEVMODEW, dmFormName) - offsetof(DEVMODEW, dmSpecVersion));
	memcpy(&w->dmLogPixels, &a->dmLogPixels, offsetof(DEVMODEW, dmICMMethod) - offsetof(DEVMODEW, dmLogPixels));
	w->dmSize = offsetof(DEVMODEW, dmICMMethod);
	w->dmDriverExtra = 0;
}
EXPORT WINBOOL WINAPI EnumDisplaySettingsExA(LPCSTR dev, DWORD n, LPDEVMODEA o, DWORD f)
{
	AUTOFREE WCHAR *w = dev ? wide_of(CP_ACP, dev, -1) : NULL;
	DEVMODEW m = { .dmSize = sizeof m };
	if (!o || !EnumDisplaySettingsExW(w, n, &m, f)) return FALSE;
	mode_narrow(&m, o);
	return TRUE;
}
EXPORT WINBOOL WINAPI EnumDisplaySettingsA(LPCSTR dev, DWORD n, LPDEVMODEA o) { return EnumDisplaySettingsExA(dev, n, o, 0); }

EXPORT LONG WINAPI ChangeDisplaySettingsExW(LPCWSTR dev, LPDEVMODEW d, HWND h, DWORD f, LPVOID p)
{
	UNUSED(h); UNUSED(p);
	int i = display_of(dev);
	if (i < 0) return DISP_CHANGE_BADPARAM;
	if (!d) {
		if (!drv) return DISP_CHANGE_SUCCESSFUL;
		for (int k = 0; k < nmons; k++) if (!dev || k == i) drv->set_mode(mons[k].name, NULL);
		screen_changed(TRUE);
		return DISP_CHANGE_SUCCESSFUL;
	}
	if (d->dmFields & DM_BITSPERPEL && d->dmBitsPerPel && d->dmBitsPerPel < 16) return DISP_CHANGE_BADMODE;
	rx_mode m[256], *best = NULL;
	int n = modes_of(i, m, COUNT(m)), cw = mons[i].r.right - mons[i].r.left, ch = mons[i].r.bottom - mons[i].r.top;
	int w = d->dmFields & DM_PELSWIDTH && d->dmPelsWidth ? (int)d->dmPelsWidth : cw, ht = d->dmFields & DM_PELSHEIGHT && d->dmPelsHeight ? (int)d->dmPelsHeight : ch;
	int hz = d->dmFields & DM_DISPLAYFREQUENCY && d->dmDisplayFrequency > 1 ? (int)d->dmDisplayFrequency : 0;
	for (int k = 0; k < n; k++) {
		if (m[k].w != w || m[k].h != ht) continue;
		int a = abs(m[k].hz1000 - (hz ? hz * 1000 : mons[i].hz1000)), b = best ? abs(best->hz1000 - (hz ? hz * 1000 : mons[i].hz1000)) : 0;
		if (hz && a >= 1000 && m[k].hz1000) continue;
		if (!best || a < b) best = &m[k];
	}
	if (!best) return DISP_CHANGE_BADMODE;
	if (f & (CDS_TEST | CDS_NORESET) || !drv) return DISP_CHANGE_SUCCESSFUL;
	if (w == cw && ht == ch && (!hz || abs(best->hz1000 - mons[i].hz1000) < 1000)) return DISP_CHANGE_SUCCESSFUL;
	if (drv->set_mode(mons[i].name, best)) return DISP_CHANGE_FAILED;
	screen_changed(TRUE);
	return DISP_CHANGE_SUCCESSFUL;
}
EXPORT LONG WINAPI ChangeDisplaySettingsExA(LPCSTR dev, LPDEVMODEA d, HWND h, DWORD f, LPVOID p)
{
	AUTOFREE WCHAR *w = dev ? wide_of(CP_ACP, dev, -1) : NULL;
	DEVMODEW m;
	if (d) mode_widen(d, &m);
	return ChangeDisplaySettingsExW(w, d ? &m : NULL, h, f, p);
}
EXPORT LONG WINAPI ChangeDisplaySettingsW(LPDEVMODEW d, DWORD f) { return ChangeDisplaySettingsExW(NULL, d, NULL, f, NULL); }
EXPORT LONG WINAPI ChangeDisplaySettingsA(LPDEVMODEA d, DWORD f) { return ChangeDisplaySettingsExA(NULL, d, NULL, f, NULL); }
/* programs that ask this way fall back to the calls above */
EXPORT LONG WINAPI GetDisplayConfigBufferSizes(UINT32 f, UINT32 *a, UINT32 *b) { UNUSED(f); if (a) *a = 0; if (b) *b = 0; return ERROR_NOT_SUPPORTED; }
EXPORT LONG WINAPI QueryDisplayConfig(UINT32 f, UINT32 *a, DISPLAYCONFIG_PATH_INFO *p, UINT32 *b, DISPLAYCONFIG_MODE_INFO *m, DISPLAYCONFIG_TOPOLOGY_ID *t) { UNUSED(f); UNUSED(a); UNUSED(p); UNUSED(b); UNUSED(m); UNUSED(t); return ERROR_NOT_SUPPORTED; }
EXPORT LONG WINAPI SetDisplayConfig(UINT32 a, DISPLAYCONFIG_PATH_INFO *p, UINT32 b, DISPLAYCONFIG_MODE_INFO *m, UINT32 f) { UNUSED(a); UNUSED(p); UNUSED(b); UNUSED(m); UNUSED(f); return ERROR_NOT_SUPPORTED; }
EXPORT LONG WINAPI DisplayConfigGetDeviceInfo(DISPLAYCONFIG_DEVICE_INFO_HEADER *p) { UNUSED(p); return ERROR_NOT_SUPPORTED; }
EXPORT LONG WINAPI DisplayConfigSetDeviceInfo(DISPLAYCONFIG_DEVICE_INFO_HEADER *p) { UNUSED(p); return ERROR_NOT_SUPPORTED; }

/* ---- sizes ------------------------------------------------------------------------------------------------------------ */

static int border = 1, scrollw = 17, scrollh = 17, captionh = 22, smcaptionh = 22, menuh = 19, padded = 4;
int metric_at(int i, int dpi)
{
#define S(v) MulDiv(v, dpi, 96)
	RECT r;
	switch (i) {
	case SM_CXSCREEN: r = first_monitor(FALSE); return rc_w(&r);
	case SM_CYSCREEN: r = first_monitor(FALSE); return rc_h(&r);
	case SM_CXVSCROLL: case SM_CXHSCROLL: case SM_CXHTHUMB: return S(scrollw);
	case SM_CYHSCROLL: case SM_CYVSCROLL: case SM_CYVTHUMB: return S(scrollh);
	case SM_CYCAPTION: return S(captionh) + 1;
	case SM_CYSMCAPTION: return S(smcaptionh) + 1;
	case SM_CXBORDER: case SM_CYBORDER: return 1;
	case SM_CXFIXEDFRAME: case SM_CYFIXEDFRAME: return 3;
	case SM_CXSIZEFRAME: case SM_CYSIZEFRAME: return S(border) + 3;
	case SM_CXPADDEDBORDER: return S(padded);
	case SM_CXICON: case SM_CYICON: case SM_CXCURSOR: case SM_CYCURSOR: return S(32) < 48 ? 32 : S(32) < 64 ? 48 : 64;
	case SM_CXSMICON: case SM_CYSMICON: return S(16);
	case SM_CYMENU: return S(menuh) + 1;
	case SM_CXMENUSIZE: case SM_CYMENUSIZE: return S(menuh);
	case SM_CXFULLSCREEN: r = first_monitor(TRUE); return rc_w(&r);
	case SM_CYFULLSCREEN: r = first_monitor(TRUE); return rc_h(&r) - S(captionh) - 1;
	case SM_CXMAXIMIZED: r = first_monitor(TRUE); return rc_w(&r) + 2 * (S(border) + 3 + S(padded));
	case SM_CYMAXIMIZED: r = first_monitor(TRUE); return rc_h(&r) + 2 * (S(border) + 3 + S(padded));
	case SM_CXMAXTRACK: r = screen_rect(); return rc_w(&r) + 2 * (S(border) + 3 + S(padded)) + 4;
	case SM_CYMAXTRACK: r = screen_rect(); return rc_h(&r) + 2 * (S(border) + 3 + S(padded)) + 4;
	case SM_CXMIN: case SM_CXMINTRACK: return S(116) + 20;
	case SM_CYMIN: case SM_CYMINTRACK: return S(captionh) + 1 + 2 * (S(border) + 3 + S(padded));
	case SM_CXSIZE: return S(36);
	case SM_CYSIZE: case SM_CXSMSIZE: case SM_CYSMSIZE: return S(22);
	case SM_CXDOUBLECLK: case SM_CYDOUBLECLK: case SM_CXDRAG: case SM_CYDRAG: return 4;
	case SM_CXICONSPACING: case SM_CYICONSPACING: return S(75);
	case SM_CXEDGE: case SM_CYEDGE: return 2;
	case SM_CXMINSPACING: case SM_CXMINIMIZED: return S(160);
	case SM_CYMINSPACING: case SM_CYMINIMIZED: return S(28);
	case SM_CXMENUCHECK: case SM_CYMENUCHECK: return S(15);
	case SM_CXFOCUSBORDER: case SM_CYFOCUSBORDER: return 1;
	case SM_XVIRTUALSCREEN: r = screen_rect(); return r.left;
	case SM_YVIRTUALSCREEN: r = screen_rect(); return r.top;
	case SM_CXVIRTUALSCREEN: r = screen_rect(); return rc_w(&r);
	case SM_CYVIRTUALSCREEN: r = screen_rect(); return rc_h(&r);
	case SM_CMONITORS: if (!nmons) screen_changed(FALSE); return nmons;
	case SM_SAMEDISPLAYFORMAT: case SM_MOUSEPRESENT: case SM_MOUSEWHEELPRESENT: case SM_MOUSEHORIZONTALWHEELPRESENT: case SM_CARETBLINKINGENABLED: case SM_IMMENABLED: return 1;
	case SM_CMOUSEBUTTONS: return 5;
	case SM_ARRANGE: return 8;
	case SM_NETWORK: return 3;
	case SM_DBCSENABLED: { CPINFO c; return GetCPInfo(GetACP(), &c) && c.MaxCharSize == 2; }
	case SM_CONVERTIBLESLATEMODE: case SM_SYSTEMDOCKED: return 1;
	}
	return 0;
}
int metric(int i) { return metric_at(i, dpi_now()); }
EXPORT int WINAPI GetSystemMetrics(int i) { return metric(i); }
EXPORT int WINAPI GetSystemMetricsForDpi(int i, UINT dpi) { return metric_at(i, (int)dpi); }

/* ---- fonts of the surface ------------------------------------------------------------------------------------------------- */

static LOGFONTW surface_font(int dpi)
{
	LOGFONTW f = { .lfHeight = -MulDiv(9, dpi, 72), .lfWeight = FW_NORMAL, .lfCharSet = DEFAULT_CHARSET, .lfQuality = DEFAULT_QUALITY };
	wcscpy(f.lfFaceName, L"Segoe UI");
	return f;
}
static NONCLIENTMETRICSW ncm_at(int dpi)
{
	NONCLIENTMETRICSW m = { .cbSize = sizeof m, .iBorderWidth = S(border), .iScrollWidth = S(scrollw), .iScrollHeight = S(scrollh), .iCaptionWidth = S(36), .iCaptionHeight = S(captionh), .iSmCaptionWidth = S(22),
		.iSmCaptionHeight = S(smcaptionh), .iMenuWidth = S(menuh), .iMenuHeight = S(menuh), .iPaddedBorderWidth = S(padded) };
	m.lfCaptionFont = m.lfSmCaptionFont = m.lfMenuFont = m.lfStatusFont = m.lfMessageFont = surface_font(dpi);
	return m;
}
const NONCLIENTMETRICSW *ncm(void)
{
	static NONCLIENTMETRICSW m;
	static int at;
	int d = dpi_now();
	if (at != d) { m = ncm_at(d); at = d; }
	return &m;
}
HFONT gui_font(int which)
{
	static HFONT f[3];
	static int at;
	int d = dpi_now();
	if (at != d) { for (int i = 0; i < 3; i++) f[i] = NULL; at = d; }
	if (!f[which]) { const NONCLIENTMETRICSW *m = ncm(); f[which] = CreateFontIndirectW(which == 1 ? &m->lfCaptionFont : which == 2 ? &m->lfSmCaptionFont : &m->lfMenuFont); }
	return f[which];
}
int text_height(HFONT f)
{
	HDC dc = CreateCompatibleDC(NULL);
	HGDIOBJ o = SelectObject(dc, f);
	TEXTMETRICW t;
	GetTextMetricsW(dc, &t);
	SelectObject(dc, o);
	DeleteDC(dc);
	return t.tmHeight + t.tmExternalLeading;
}
static void font_narrow(const LOGFONTW *w, LOGFONTA *a) { memcpy(a, w, offsetof(LOGFONTA, lfFaceName)); WideCharToMultiByte(CP_ACP, 0, w->lfFaceName, -1, a->lfFaceName, LF_FACESIZE, NULL, NULL); }

/* ---- settings ------------------------------------------------------------------------------------------------------------------ */

static UINT dblclick = 500;
/* those that are one number: action to read, action to change, value */
static struct { WORD get, set; LONG v; } num[] = {
	{ SPI_GETBEEP, SPI_SETBEEP, 1 }, { SPI_GETBORDER, SPI_SETBORDER, 1 }, { SPI_GETKEYBOARDSPEED, SPI_SETKEYBOARDSPEED, 31 }, { SPI_GETKEYBOARDDELAY, SPI_SETKEYBOARDDELAY, 1 }, { SPI_GETSCREENSAVETIMEOUT, SPI_SETSCREENSAVETIMEOUT, 0 },
	{ SPI_GETSCREENSAVEACTIVE, SPI_SETSCREENSAVEACTIVE, 0 }, { SPI_GETGRIDGRANULARITY, SPI_SETGRIDGRANULARITY, 0 }, { SPI_GETICONTITLEWRAP, SPI_SETICONTITLEWRAP, 1 }, { SPI_GETMENUDROPALIGNMENT, SPI_SETMENUDROPALIGNMENT, 0 },
	{ SPI_GETFASTTASKSWITCH, SPI_SETFASTTASKSWITCH, 1 }, { SPI_GETDRAGFULLWINDOWS, SPI_SETDRAGFULLWINDOWS, 1 }, { SPI_GETSHOWSOUNDS, SPI_SETSHOWSOUNDS, 0 }, { SPI_GETKEYBOARDPREF, SPI_SETKEYBOARDPREF, 0 },
	{ SPI_GETSCREENREADER, SPI_SETSCREENREADER, 0 }, { SPI_GETFONTSMOOTHING, SPI_SETFONTSMOOTHING, 1 }, { SPI_GETLOWPOWERACTIVE, SPI_SETLOWPOWERACTIVE, 0 }, { SPI_GETPOWEROFFACTIVE, SPI_SETPOWEROFFACTIVE, 0 },
	{ SPI_GETSNAPTODEFBUTTON, SPI_SETSNAPTODEFBUTTON, 0 }, { SPI_GETWHEELSCROLLLINES, SPI_SETWHEELSCROLLLINES, 3 }, { SPI_GETWHEELSCROLLCHARS, SPI_SETWHEELSCROLLCHARS, 3 }, { SPI_GETMENUSHOWDELAY, SPI_SETMENUSHOWDELAY, 400 },
	{ SPI_GETMOUSEHOVERWIDTH, SPI_SETMOUSEHOVERWIDTH, 4 }, { SPI_GETMOUSEHOVERHEIGHT, SPI_SETMOUSEHOVERHEIGHT, 4 }, { SPI_GETMOUSEHOVERTIME, SPI_SETMOUSEHOVERTIME, 400 }, { SPI_GETMOUSESPEED, SPI_SETMOUSESPEED, 10 },
	{ SPI_GETSCREENSAVERRUNNING, SPI_SETSCREENSAVERRUNNING, 0 }, { SPI_GETMOUSETRAILS, SPI_SETMOUSETRAILS, 0 }, { SPI_GETMOUSESONAR, SPI_SETMOUSESONAR, 0 }, { SPI_GETMOUSECLICKLOCK, SPI_SETMOUSECLICKLOCK, 0 },
	{ SPI_GETMOUSEVANISH, SPI_SETMOUSEVANISH, 1 }, { SPI_GETSHOWIMEUI, SPI_SETSHOWIMEUI, 1 }, { SPI_GETBLOCKSENDINPUTRESETS, SPI_SETBLOCKSENDINPUTRESETS, 0 },
	/* from 0x1000 on: animations and other effects */
	{ SPI_GETACTIVEWINDOWTRACKING, SPI_SETACTIVEWINDOWTRACKING, 0 }, { SPI_GETMENUANIMATION, SPI_SETMENUANIMATION, 0 }, { SPI_GETCOMBOBOXANIMATION, SPI_SETCOMBOBOXANIMATION, 0 }, { SPI_GETLISTBOXSMOOTHSCROLLING, SPI_SETLISTBOXSMOOTHSCROLLING, 0 },
	{ SPI_GETGRADIENTCAPTIONS, SPI_SETGRADIENTCAPTIONS, 1 }, { SPI_GETKEYBOARDCUES, SPI_SETKEYBOARDCUES, 0 }, { SPI_GETACTIVEWNDTRKZORDER, SPI_SETACTIVEWNDTRKZORDER, 0 }, { SPI_GETHOTTRACKING, SPI_SETHOTTRACKING, 1 },
	{ SPI_GETMENUFADE, SPI_SETMENUFADE, 0 }, { SPI_GETSELECTIONFADE, SPI_SETSELECTIONFADE, 0 }, { SPI_GETTOOLTIPANIMATION, SPI_SETTOOLTIPANIMATION, 0 }, { SPI_GETTOOLTIPFADE, SPI_SETTOOLTIPFADE, 0 },
	{ SPI_GETCURSORSHADOW, SPI_SETCURSORSHADOW, 0 }, { SPI_GETUIEFFECTS, SPI_SETUIEFFECTS, 1 }, { SPI_GETDISABLEOVERLAPPEDCONTENT, SPI_SETDISABLEOVERLAPPEDCONTENT, 0 }, { SPI_GETCLIENTAREAANIMATION, SPI_SETCLIENTAREAANIMATION, 1 },
	{ SPI_GETFOREGROUNDLOCKTIMEOUT, SPI_SETFOREGROUNDLOCKTIMEOUT, 0 }, { SPI_GETACTIVEWNDTRKTIMEOUT, SPI_SETACTIVEWNDTRKTIMEOUT, 500 }, { SPI_GETFOREGROUNDFLASHCOUNT, SPI_SETFOREGROUNDFLASHCOUNT, 7 }, { SPI_GETCARETWIDTH, SPI_SETCARETWIDTH, 1 },
	{ SPI_GETMOUSECLICKLOCKTIME, SPI_SETMOUSECLICKLOCKTIME, 1200 }, { SPI_GETFONTSMOOTHINGTYPE, SPI_SETFONTSMOOTHINGTYPE, 1 }, { SPI_GETFONTSMOOTHINGCONTRAST, SPI_SETFONTSMOOTHINGCONTRAST, 1400 }, { SPI_GETFOCUSBORDERWIDTH, SPI_SETFOCUSBORDERWIDTH, 1 },
	{ SPI_GETFOCUSBORDERHEIGHT, SPI_SETFOCUSBORDERHEIGHT, 1 }, { SPI_GETFONTSMOOTHINGORIENTATION, SPI_SETFONTSMOOTHINGORIENTATION, 1 }, { SPI_GETFLATMENU, SPI_SETFLATMENU, 1 }, { SPI_GETDROPSHADOW, SPI_SETDROPSHADOW, 1 },
};
static const struct { WORD get; WORD size; } plain[] = {        /* structures whose first member is their size: all switched off */
	{ SPI_GETFILTERKEYS, sizeof(FILTERKEYS) }, { SPI_GETTOGGLEKEYS, sizeof(TOGGLEKEYS) }, { SPI_GETMOUSEKEYS, sizeof(MOUSEKEYS) }, { SPI_GETSTICKYKEYS, sizeof(STICKYKEYS) }, { SPI_GETACCESSTIMEOUT, sizeof(ACCESSTIMEOUT) },
	{ SPI_GETSERIALKEYS, sizeof(SERIALKEYSW) }, { SPI_GETSOUNDSENTRY, sizeof(SOUNDSENTRYW) }, { SPI_GETHIGHCONTRAST, sizeof(HIGHCONTRASTW) },
};

static BOOL param(UINT a, UINT u, PVOID p, UINT f, int dpi, BOOL ansi)
{
	UNUSED(f);
	for (int i = 0; i < COUNT(num); i++) {
		if (num[i].get == a) { if (!p) return fail(ERROR_NOACCESS); *(LONG *)p = num[i].v; return TRUE; }
		if (num[i].set == a) { num[i].v = a >= 0x1000 || a == SPI_SETMOUSESPEED ? (LONG)(LONG_PTR)p : (LONG)u; return TRUE; }
	}
	for (int i = 0; i < COUNT(plain); i++) if (plain[i].get == a) {
		UINT n = p ? *(UINT *)p : 0;
		if (!n || n > plain[i].size) return fail(ERROR_INVALID_PARAMETER);
		memset((BYTE *)p + 4, 0, n - 4);
		return TRUE;
	}
	switch (a) {
	case SPI_GETWORKAREA: if (!p) return fail(ERROR_NOACCESS); *(RECT *)p = first_monitor(TRUE); return TRUE;
	case SPI_GETNONCLIENTMETRICS: {
		NONCLIENTMETRICSW m = ncm_at(dpi);
		if (!p) return fail(ERROR_NOACCESS);
		if (!ansi) { UINT n = *(UINT *)p; if (n != sizeof m && n != sizeof m - 4) return fail(ERROR_INVALID_PARAMETER); m.cbSize = n; memcpy(p, &m, n); return TRUE; }
		NONCLIENTMETRICSA *o = p;
		if (o->cbSize != sizeof *o && o->cbSize != sizeof *o - 4) return fail(ERROR_INVALID_PARAMETER);
		o->iBorderWidth = m.iBorderWidth; o->iScrollWidth = m.iScrollWidth; o->iScrollHeight = m.iScrollHeight; o->iCaptionWidth = m.iCaptionWidth; o->iCaptionHeight = m.iCaptionHeight;
		o->iSmCaptionWidth = m.iSmCaptionWidth; o->iSmCaptionHeight = m.iSmCaptionHeight; o->iMenuWidth = m.iMenuWidth; o->iMenuHeight = m.iMenuHeight;
		font_narrow(&m.lfCaptionFont, &o->lfCaptionFont); font_narrow(&m.lfSmCaptionFont, &o->lfSmCaptionFont); font_narrow(&m.lfMenuFont, &o->lfMenuFont);
		font_narrow(&m.lfStatusFont, &o->lfStatusFont); font_narrow(&m.lfMessageFont, &o->lfMessageFont);
		if (o->cbSize == sizeof *o) o->iPaddedBorderWidth = m.iPaddedBorderWidth;
		return TRUE;
	}
	case SPI_SETNONCLIENTMETRICS: return TRUE;
	case SPI_GETICONTITLELOGFONT: { LOGFONTW l = surface_font(dpi); if (!p) return FALSE; if (ansi) font_narrow(&l, p); else memcpy(p, &l, min(u ? u : sizeof l, sizeof l)); return TRUE; }
	case SPI_GETICONMETRICS: {
		LOGFONTW l = surface_font(dpi);
		if (ansi) { ICONMETRICSA *o = p; if (!o || o->cbSize != sizeof *o) return fail(ERROR_INVALID_PARAMETER); o->iHorzSpacing = o->iVertSpacing = S(75); o->iTitleWrap = 1; font_narrow(&l, &o->lfFont); }
		else { ICONMETRICSW *o = p; if (!o || o->cbSize != sizeof *o) return fail(ERROR_INVALID_PARAMETER); o->iHorzSpacing = o->iVertSpacing = S(75); o->iTitleWrap = 1; o->lfFont = l; }
		return TRUE;
	}
	case SPI_GETMINIMIZEDMETRICS: { MINIMIZEDMETRICS *o = p; if (!o || o->cbSize != sizeof *o) return fail(ERROR_INVALID_PARAMETER); *o = (MINIMIZEDMETRICS){ sizeof *o, S(154), 0, 0, 8 }; return TRUE; }
	case SPI_GETANIMATION: { ANIMATIONINFO *o = p; if (!o) return FALSE; o->iMinAnimate = 0; return TRUE; }
	case SPI_GETMOUSE: if (!p) return FALSE; ((int *)p)[0] = 6; ((int *)p)[1] = 10; ((int *)p)[2] = 1; return TRUE;
	case SPI_ICONHORIZONTALSPACING: case SPI_ICONVERTICALSPACING: if (p) *(int *)p = S(75); return TRUE;
	case SPI_GETDEFAULTINPUTLANG: if (!p) return FALSE; *(HKL *)p = GetKeyboardLayout(0); return TRUE;
	case SPI_GETDESKWALLPAPER: if (!p || !u) return FALSE; if (ansi) *(char *)p = 0; else *(WCHAR *)p = 0; return TRUE;
	case SPI_SETDOUBLECLICKTIME: SetDoubleClickTime(u); return TRUE;
	case SPI_GETWINDOWSEXTENSION: return TRUE;
	case SPI_SETDESKWALLPAPER: case SPI_SETDESKPATTERN: case SPI_SETICONS: case SPI_SETCURSORS: case SPI_SETDOUBLECLKWIDTH: case SPI_SETDOUBLECLKHEIGHT: case SPI_SETMOUSEBUTTONSWAP: case SPI_SETMOUSE: case SPI_SETANIMATION:
	case SPI_SETHIGHCONTRAST: case SPI_SETSTICKYKEYS: case SPI_SETTOGGLEKEYS: case SPI_SETFILTERKEYS: case SPI_SETMOUSEKEYS: case SPI_SETWORKAREA: case SPI_SETDRAGWIDTH: case SPI_SETDRAGHEIGHT: return TRUE;
	}
	if (RtxTrace()) RtxLog("user32: SystemParametersInfo action %x is not known\n", a);
	return fail(ERROR_INVALID_PARAMETER);
}
EXPORT WINBOOL WINAPI SystemParametersInfoW(UINT a, UINT u, PVOID p, UINT f) { return param(a, u, p, f, dpi_now(), FALSE); }
EXPORT WINBOOL WINAPI SystemParametersInfoA(UINT a, UINT u, PVOID p, UINT f) { return param(a, u, p, f, dpi_now(), TRUE); }
EXPORT WINBOOL WINAPI SystemParametersInfoForDpi(UINT a, UINT u, PVOID p, UINT f, UINT dpi) { return param(a, u, p, f, (int)dpi, FALSE); }

EXPORT UINT WINAPI GetDoubleClickTime(void) { return dblclick; }
EXPORT WINBOOL WINAPI SetDoubleClickTime(UINT ms) { dblclick = !ms || ms > 5000 ? 500 : ms; return TRUE; }
