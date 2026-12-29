/* SPDX-License-Identifier: EUPL-1.2 */
/* misc.c: the rest: event hooks, window stations and desktops, pointers and touch, power, and calls that only have to be there */
#include "user.h"
#include "names.h"
#include <dde.h>
#include <ddeml.h>

/* ---- events for helpers that watch windows (accessibility) -------------------------------------------------------- */

struct evhook { struct evhook *next; DWORD lo, hi, tid, flags; WINEVENTPROC fn; DWORD owner; };
static struct evhook *evhooks;

EXPORT HWINEVENTHOOK WINAPI SetWinEventHook(DWORD lo, DWORD hi, HMODULE m, WINEVENTPROC fn, DWORD pid, DWORD tid, DWORD f)
{
	UNUSED(m);
	if (!fn) { SetLastError(ERROR_INVALID_FILTER_PROC); return NULL; }
	struct evhook *h = mem_get(sizeof *h);
	if (!h) return NULL;
	*h = (struct evhook){ NULL, lo, hi, tid, f, fn, GetCurrentThreadId() };
	/* events of other processes are not told: for another one there is nothing to report */
	if (pid && pid != GetCurrentProcessId()) h->lo = 1, h->hi = 0;
	user_lock();
	h->next = evhooks;
	evhooks = h;
	user_unlock();
	return (HWINEVENTHOOK)h;
}
EXPORT WINBOOL WINAPI UnhookWinEvent(HWINEVENTHOOK k)
{
	BOOL ok = FALSE;
	user_lock();
	for (struct evhook **p = &evhooks; *p; p = &(*p)->next) if (*p == (struct evhook *)k) { struct evhook *h = *p; *p = h->next; mem_put(h); ok = TRUE; break; }
	user_unlock();
	return ok ? TRUE : fail(ERROR_INVALID_HANDLE);
}
void event_notify(DWORD ev, HWND h, LONG obj, LONG child)
{
	if (!evhooks) return;
	struct { WINEVENTPROC fn; HWINEVENTHOOK h; } list[32];
	int n = 0;
	DWORD me = GetCurrentThreadId();
	user_lock();
	/* only hooks of this thread: another thread would have to be waiting for messages to be called */
	for (const struct evhook *k = evhooks; k && n < COUNT(list); k = k->next)
		if (ev >= k->lo && ev <= k->hi && (!k->tid || k->tid == me) && !(k->flags & (WINEVENT_SKIPOWNPROCESS)) && !(k->flags & WINEVENT_SKIPOWNTHREAD && k->owner == me)) { list[n].fn = k->fn; list[n++].h = (HWINEVENTHOOK)k; }
	user_unlock();
	for (int i = 0; i < n; i++) list[i].fn(list[i].h, ev, h, obj, child, me, GetTickCount());
}
EXPORT VOID WINAPI NotifyWinEvent(DWORD ev, HWND h, LONG obj, LONG child) { event_notify(ev, h, obj, child); }
EXPORT WINBOOL WINAPI IsWinEventHookInstalled(DWORD ev) { for (const struct evhook *k = evhooks; k; k = k->next) if (ev >= k->lo && ev <= k->hi) return TRUE; return FALSE; }

/* ---- window stations and desktops: there is one of each ------------------------------------------------------------- */

#define STATION ((HWINSTA)(ULONG_PTR)0x20)
#define DESK ((HDESK)(ULONG_PTR)0x24)
EXPORT HWINSTA WINAPI GetProcessWindowStation(void) { return STATION; }
EXPORT WINBOOL WINAPI SetProcessWindowStation(HWINSTA h) { return h == STATION; }
EXPORT HWINSTA WINAPI OpenWindowStationW(LPCWSTR n, WINBOOL in, ACCESS_MASK a) { UNUSED(in); UNUSED(a); if (n && !_wcsicmp(n, L"WinSta0")) return STATION; SetLastError(ERROR_FILE_NOT_FOUND); return NULL; }
EXPORT HWINSTA WINAPI OpenWindowStationA(LPCSTR n, WINBOOL in, ACCESS_MASK a) { AUTOFREE WCHAR *w = n ? wide_of(CP_ACP, n, -1) : NULL; return OpenWindowStationW(w, in, a); }
EXPORT HWINSTA WINAPI CreateWindowStationW(LPCWSTR n, DWORD f, ACCESS_MASK a, LPSECURITY_ATTRIBUTES s) { UNUSED(n); UNUSED(f); UNUSED(a); UNUSED(s); return STATION; }
EXPORT HWINSTA WINAPI CreateWindowStationA(LPCSTR n, DWORD f, ACCESS_MASK a, LPSECURITY_ATTRIBUTES s) { UNUSED(n); UNUSED(f); UNUSED(a); UNUSED(s); return STATION; }
EXPORT WINBOOL WINAPI CloseWindowStation(HWINSTA h) { return h == STATION; }
EXPORT WINBOOL WINAPI EnumWindowStationsW(WINSTAENUMPROCW fn, LPARAM lp) { WCHAR n[] = L"WinSta0"; return fn(n, lp); }
EXPORT WINBOOL WINAPI EnumWindowStationsA(WINSTAENUMPROCA fn, LPARAM lp) { char n[] = "WinSta0"; return fn(n, lp); }
EXPORT HDESK WINAPI GetThreadDesktop(DWORD t) { UNUSED(t); return DESK; }
EXPORT WINBOOL WINAPI SetThreadDesktop(HDESK h) { return h == DESK; }
EXPORT HDESK WINAPI OpenInputDesktop(DWORD f, WINBOOL in, ACCESS_MASK a) { UNUSED(f); UNUSED(in); UNUSED(a); return DESK; }
EXPORT HDESK WINAPI OpenDesktopW(LPCWSTR n, DWORD f, WINBOOL in, ACCESS_MASK a) { UNUSED(f); UNUSED(in); UNUSED(a); if (n && !_wcsicmp(n, L"Default")) return DESK; SetLastError(ERROR_FILE_NOT_FOUND); return NULL; }
EXPORT HDESK WINAPI OpenDesktopA(LPCSTR n, DWORD f, WINBOOL in, ACCESS_MASK a) { AUTOFREE WCHAR *w = n ? wide_of(CP_ACP, n, -1) : NULL; return OpenDesktopW(w, f, in, a); }
EXPORT HDESK WINAPI CreateDesktopW(LPCWSTR n, LPCWSTR d, LPDEVMODEW m, DWORD f, ACCESS_MASK a, LPSECURITY_ATTRIBUTES s) { UNUSED(n); UNUSED(d); UNUSED(m); UNUSED(f); UNUSED(a); UNUSED(s); SetLastError(ERROR_ACCESS_DENIED); return NULL; }
EXPORT HDESK WINAPI CreateDesktopA(LPCSTR n, LPCSTR d, LPDEVMODEA m, DWORD f, ACCESS_MASK a, LPSECURITY_ATTRIBUTES s) { UNUSED(n); UNUSED(d); UNUSED(m); UNUSED(f); UNUSED(a); UNUSED(s); SetLastError(ERROR_ACCESS_DENIED); return NULL; }
EXPORT WINBOOL WINAPI CloseDesktop(HDESK h) { return h == DESK; }
EXPORT WINBOOL WINAPI SwitchDesktop(HDESK h) { return h == DESK; }
EXPORT WINBOOL WINAPI EnumDesktopsW(HWINSTA s, DESKTOPENUMPROCW fn, LPARAM lp) { WCHAR n[] = L"Default"; UNUSED(s); return fn(n, lp); }
EXPORT WINBOOL WINAPI EnumDesktopsA(HWINSTA s, DESKTOPENUMPROCA fn, LPARAM lp) { char n[] = "Default"; UNUSED(s); return fn(n, lp); }
EXPORT WINBOOL WINAPI GetUserObjectInformationW(HANDLE h, int i, PVOID p, DWORD n, LPDWORD need)
{
	const WCHAR *s = i == UOI_NAME ? (h == (HANDLE)STATION ? L"WinSta0" : L"Default") : i == UOI_TYPE ? (h == (HANDLE)STATION ? L"WindowStation" : L"Desktop") : NULL;
	USEROBJECTFLAGS f = { FALSE, FALSE, WSF_VISIBLE };
	const void *d = s ? (const void *)s : &f;
	DWORD k = s ? (DWORD)(wcslen(s) + 1) * 2 : sizeof f;
	if (i != UOI_FLAGS && !s) { if (need) *need = 0; return i == UOI_USER_SID ? TRUE : fail(ERROR_INVALID_PARAMETER); }
	if (need) *need = k;
	if (!p || n < k) return fail(ERROR_INSUFFICIENT_BUFFER);
	memcpy(p, d, k);
	return TRUE;
}
EXPORT WINBOOL WINAPI GetUserObjectInformationA(HANDLE h, int i, PVOID p, DWORD n, LPDWORD need)
{
	WCHAR w[32];
	if (i != UOI_NAME && i != UOI_TYPE) return GetUserObjectInformationW(h, i, p, n, need);
	GetUserObjectInformationW(h, i, w, sizeof w, NULL);
	DWORD k = (DWORD)wcslen(w) + 1;
	if (need) *need = k;
	if (!p || n < k) return fail(ERROR_INSUFFICIENT_BUFFER);
	for (DWORD j = 0; j < k; j++) ((char *)p)[j] = (char)w[j];
	return TRUE;
}
EXPORT WINBOOL WINAPI SetUserObjectInformationW(HANDLE h, int i, PVOID p, DWORD n) { UNUSED(h); UNUSED(i); UNUSED(p); UNUSED(n); return TRUE; }
EXPORT WINBOOL WINAPI SetUserObjectInformationA(HANDLE h, int i, PVOID p, DWORD n) { UNUSED(h); UNUSED(i); UNUSED(p); UNUSED(n); return TRUE; }
EXPORT WINBOOL WINAPI GetUserObjectSecurity(HANDLE h, PSECURITY_INFORMATION i, PSECURITY_DESCRIPTOR s, DWORD n, LPDWORD need) { UNUSED(h); UNUSED(i); UNUSED(s); UNUSED(n); if (need) *need = 0; return fail(ERROR_CALL_NOT_IMPLEMENTED); }
EXPORT WINBOOL WINAPI SetUserObjectSecurity(HANDLE h, PSECURITY_INFORMATION i, PSECURITY_DESCRIPTOR s) { UNUSED(h); UNUSED(i); UNUSED(s); return TRUE; }

/* ---- touch, pen and pointer messages: the mouse is the only pointer ------------------------------------------------------ */

EXPORT WINBOOL WINAPI RegisterTouchWindow(HWND h, ULONG f) { struct wnd *w = wnd_get(h); UNUSED(f); if (w) w->touch = 1; return w != NULL; }
EXPORT WINBOOL WINAPI UnregisterTouchWindow(HWND h) { struct wnd *w = wnd_get(h); if (w) w->touch = 0; return w != NULL; }
EXPORT WINBOOL WINAPI IsTouchWindow(HWND h, PULONG f) { struct wnd *w = wnd_get(h); if (f) *f = 0; return w && w->touch; }
EXPORT WINBOOL WINAPI GetTouchInputInfo(HTOUCHINPUT h, UINT n, PTOUCHINPUT p, int size) { UNUSED(h); UNUSED(n); UNUSED(p); UNUSED(size); return fail(ERROR_INVALID_HANDLE); }
EXPORT WINBOOL WINAPI CloseTouchInputHandle(HTOUCHINPUT h) { UNUSED(h); return fail(ERROR_INVALID_HANDLE); }
EXPORT WINBOOL WINAPI GetGestureInfo(HGESTUREINFO h, PGESTUREINFO p) { UNUSED(h); UNUSED(p); return fail(ERROR_INVALID_HANDLE); }
EXPORT WINBOOL WINAPI GetGestureExtraArgs(HGESTUREINFO h, UINT n, PBYTE p) { UNUSED(h); UNUSED(n); UNUSED(p); return fail(ERROR_INVALID_HANDLE); }
EXPORT WINBOOL WINAPI CloseGestureInfoHandle(HGESTUREINFO h) { UNUSED(h); return fail(ERROR_INVALID_HANDLE); }
EXPORT WINBOOL WINAPI SetGestureConfig(HWND h, DWORD r, UINT n, PGESTURECONFIG c, UINT size) { UNUSED(h); UNUSED(r); UNUSED(n); UNUSED(c); UNUSED(size); return TRUE; }
EXPORT WINBOOL WINAPI GetGestureConfig(HWND h, DWORD r, DWORD f, PUINT n, PGESTURECONFIG c, UINT size) { UNUSED(h); UNUSED(r); UNUSED(f); UNUSED(c); UNUSED(size); if (n) *n = 0; return TRUE; }
EXPORT WINBOOL WINAPI EnableMouseInPointer(WINBOOL on) { UNUSED(on); return fail(ERROR_ACCESS_DENIED); }
EXPORT WINBOOL WINAPI IsMouseInPointerEnabled(void) { return FALSE; }
EXPORT WINBOOL WINAPI GetPointerType(UINT32 id, POINTER_INPUT_TYPE *t) { UNUSED(id); UNUSED(t); return fail(ERROR_INVALID_PARAMETER); }
EXPORT WINBOOL WINAPI GetPointerInfo(UINT32 id, POINTER_INFO *p) { UNUSED(id); UNUSED(p); return fail(ERROR_INVALID_PARAMETER); }
EXPORT WINBOOL WINAPI GetPointerInfoHistory(UINT32 id, UINT32 *n, POINTER_INFO *p) { UNUSED(id); UNUSED(n); UNUSED(p); return fail(ERROR_INVALID_PARAMETER); }
EXPORT WINBOOL WINAPI GetPointerFrameInfo(UINT32 id, UINT32 *n, POINTER_INFO *p) { UNUSED(id); UNUSED(n); UNUSED(p); return fail(ERROR_INVALID_PARAMETER); }
EXPORT WINBOOL WINAPI GetPointerTouchInfo(UINT32 id, POINTER_TOUCH_INFO *p) { UNUSED(id); UNUSED(p); return fail(ERROR_INVALID_PARAMETER); }
EXPORT WINBOOL WINAPI GetPointerPenInfo(UINT32 id, POINTER_PEN_INFO *p) { UNUSED(id); UNUSED(p); return fail(ERROR_INVALID_PARAMETER); }
EXPORT WINBOOL WINAPI GetPointerCursorId(UINT32 id, UINT32 *c) { UNUSED(id); UNUSED(c); return fail(ERROR_INVALID_PARAMETER); }
EXPORT WINBOOL WINAPI GetPointerFrameTouchInfo(UINT32 id, UINT32 *n, POINTER_TOUCH_INFO *p) { UNUSED(id); UNUSED(n); UNUSED(p); return fail(ERROR_INVALID_PARAMETER); }
EXPORT WINBOOL WINAPI GetPointerFrameTouchInfoHistory(UINT32 id, UINT32 *e, UINT32 *n, POINTER_TOUCH_INFO *p) { UNUSED(id); UNUSED(e); UNUSED(n); UNUSED(p); return fail(ERROR_INVALID_PARAMETER); }
EXPORT WINBOOL WINAPI GetPointerPenInfoHistory(UINT32 id, UINT32 *n, POINTER_PEN_INFO *p) { UNUSED(id); UNUSED(n); UNUSED(p); return fail(ERROR_INVALID_PARAMETER); }
EXPORT WINBOOL WINAPI GetPointerDeviceRects(HANDLE d, RECT *a, RECT *b) { UNUSED(d); UNUSED(a); UNUSED(b); return fail(ERROR_INVALID_PARAMETER); }
/* the screen does not turn by itself */
EXPORT WINBOOL WINAPI GetDisplayAutoRotationPreferences(ORIENTATION_PREFERENCE *o) { if (!o) return fail(ERROR_INVALID_PARAMETER); *o = ORIENTATION_PREFERENCE_NONE; return TRUE; }
EXPORT WINBOOL WINAPI SetDisplayAutoRotationPreferences(ORIENTATION_PREFERENCE o) { UNUSED(o); return TRUE; }
EXPORT WINBOOL WINAPI SkipPointerFrameMessages(UINT32 id) { UNUSED(id); return FALSE; }
EXPORT LRESULT WINAPI PackTouchHitTestingProximityEvaluation(const TOUCH_HIT_TESTING_INPUT *a, const TOUCH_HIT_TESTING_PROXIMITY_EVALUATION *b) { UNUSED(a); UNUSED(b); return 0; }
EXPORT WINBOOL WINAPI RegisterTouchHitTestingWindow(HWND h, ULONG v) { UNUSED(h); UNUSED(v); return TRUE; }
EXPORT WINBOOL WINAPI RegisterPointerInputTarget(HWND h, POINTER_INPUT_TYPE t) { UNUSED(h); UNUSED(t); return fail(ERROR_ACCESS_DENIED); }
EXPORT WINBOOL WINAPI SetWindowFeedbackSetting(HWND h, FEEDBACK_TYPE t, DWORD f, UINT32 n, const VOID *p) { UNUSED(h); UNUSED(t); UNUSED(f); UNUSED(n); UNUSED(p); return TRUE; }
EXPORT WINBOOL WINAPI GetWindowFeedbackSetting(HWND h, FEEDBACK_TYPE t, DWORD f, UINT32 *n, VOID *p) { UNUSED(h); UNUSED(t); UNUSED(f); UNUSED(n); UNUSED(p); return FALSE; }
EXPORT WINBOOL WINAPI GetPointerDevices(UINT32 *n, POINTER_DEVICE_INFO *p) { UNUSED(p); if (n) *n = 0; return TRUE; }
EXPORT WINBOOL WINAPI GetCurrentInputMessageSource(INPUT_MESSAGE_SOURCE *s) { if (!s) return fail(ERROR_INVALID_PARAMETER); s->deviceType = IMDT_UNAVAILABLE; s->originId = IMO_UNAVAILABLE; return TRUE; }
EXPORT WINBOOL WINAPI GetCIMSSM(INPUT_MESSAGE_SOURCE *s) { return GetCurrentInputMessageSource(s); }
EXPORT WINBOOL WINAPI InitializeTouchInjection(UINT32 n, DWORD m) { UNUSED(n); UNUSED(m); return TRUE; }
EXPORT WINBOOL WINAPI InjectTouchInput(UINT32 n, const POINTER_TOUCH_INFO *p) { UNUSED(n); UNUSED(p); return fail(ERROR_NOT_SUPPORTED); }

/* ---- power, sessions, devices, end of the session --------------------------------------------------------------------------- */

EXPORT HPOWERNOTIFY WINAPI RegisterPowerSettingNotification(HANDLE h, LPCGUID g, DWORD f) { UNUSED(g); UNUSED(f); return (HPOWERNOTIFY)h; }
EXPORT WINBOOL WINAPI UnregisterPowerSettingNotification(HPOWERNOTIFY h) { UNUSED(h); return TRUE; }
EXPORT HPOWERNOTIFY WINAPI RegisterSuspendResumeNotification(HANDLE h, DWORD f) { UNUSED(f); return (HPOWERNOTIFY)h; }
EXPORT WINBOOL WINAPI UnregisterSuspendResumeNotification(HPOWERNOTIFY h) { UNUSED(h); return TRUE; }
EXPORT HDEVNOTIFY WINAPI RegisterDeviceNotificationW(HANDLE h, LPVOID filter, DWORD f) { UNUSED(h); UNUSED(filter); UNUSED(f); return (HDEVNOTIFY)mem_get(8); }
EXPORT HDEVNOTIFY WINAPI RegisterDeviceNotificationA(HANDLE h, LPVOID filter, DWORD f) { return RegisterDeviceNotificationW(h, filter, f); }
EXPORT WINBOOL WINAPI UnregisterDeviceNotification(HDEVNOTIFY h) { mem_put(h); return h != NULL; }
EXPORT WINBOOL WINAPI ExitWindowsEx(UINT f, DWORD why) { UNUSED(f); UNUSED(why); return fail(ERROR_PRIVILEGE_NOT_HELD); }
EXPORT WINBOOL WINAPI LockWorkStation(void) { return fail(ERROR_NOT_SUPPORTED); }
EXPORT WINBOOL WINAPI ShutdownBlockReasonCreate(HWND h, LPCWSTR s) { UNUSED(s); return wnd_get(h) != NULL; }
EXPORT WINBOOL WINAPI ShutdownBlockReasonDestroy(HWND h) { return wnd_get(h) != NULL; }
EXPORT WINBOOL WINAPI ShutdownBlockReasonQuery(HWND h, LPWSTR b, DWORD *n) { UNUSED(h); UNUSED(b); if (n) *n = 0; return FALSE; }
EXPORT WINBOOL WINAPI RegisterShellHookWindow(HWND h) { return wnd_get(h) != NULL; }
EXPORT WINBOOL WINAPI DeregisterShellHookWindow(HWND h) { return wnd_get(h) != NULL; }
EXPORT DWORD WINAPI GetGuiResources(HANDLE p, DWORD f) { UNUSED(p); UNUSED(f); return 50; }
EXPORT WINBOOL WINAPI UserHandleGrantAccess(HANDLE h, HANDLE j, WINBOOL g) { UNUSED(h); UNUSED(j); UNUSED(g); return TRUE; }
EXPORT WINBOOL WINAPI SetProcessRestrictionExemption(WINBOOL v) { UNUSED(v); return TRUE; }
EXPORT WINBOOL WINAPI WinHelpW(HWND h, LPCWSTR f, UINT c, ULONG_PTR d) { UNUSED(h); UNUSED(f); UNUSED(c); UNUSED(d); return fail(ERROR_FILE_NOT_FOUND); }
EXPORT WINBOOL WINAPI WinHelpA(HWND h, LPCSTR f, UINT c, ULONG_PTR d) { UNUSED(h); UNUSED(f); UNUSED(c); UNUSED(d); return fail(ERROR_FILE_NOT_FOUND); }
EXPORT WINBOOL WINAPI RegisterServicesProcess(DWORD p) { UNUSED(p); return TRUE; }
EXPORT DWORD WINAPI RegisterTasklist(DWORD p) { UNUSED(p); return 1; }
EXPORT VOID WINAPI SetLastErrorEx(DWORD e, DWORD t) { UNUSED(t); SetLastError(e); }
EXPORT WINBOOL WINAPI GetAltTabInfoW(HWND h, int i, PALTTABINFO p, LPWSTR s, UINT n) { UNUSED(h); UNUSED(i); UNUSED(p); UNUSED(s); UNUSED(n); return FALSE; }
EXPORT WINBOOL WINAPI GetAltTabInfoA(HWND h, int i, PALTTABINFO p, LPSTR s, UINT n) { UNUSED(h); UNUSED(i); UNUSED(p); UNUSED(s); UNUSED(n); return FALSE; }

/* undocumented, but asked for by many: blur and accent colours of windows. There are none */
struct comp { DWORD what; PVOID data; SIZE_T size; };
EXPORT BOOL WINAPI SetWindowCompositionAttribute(HWND h, struct comp *c) { UNUSED(h); UNUSED(c); return TRUE; }
EXPORT BOOL WINAPI GetWindowCompositionAttribute(HWND h, struct comp *c) { UNUSED(h); UNUSED(c); return FALSE; }

/* ---- DDE: no other program answers --------------------------------------------------------------------------------------------- */

EXPORT LPARAM WINAPI PackDDElParam(UINT m, UINT_PTR lo, UINT_PTR hi)
{
	if (m != WM_DDE_ACK && m != WM_DDE_ADVISE && m != WM_DDE_DATA && m != WM_DDE_POKE) return m == WM_DDE_EXECUTE ? (LPARAM)hi : MAKELPARAM(lo, hi);
	HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, 2 * sizeof(UINT_PTR));
	UINT_PTR *p = g ? GlobalLock(g) : NULL;
	if (!p) return 0;
	p[0] = lo; p[1] = hi;
	GlobalUnlock(g);
	return (LPARAM)g;
}
EXPORT WINBOOL WINAPI UnpackDDElParam(UINT m, LPARAM l, PUINT_PTR lo, PUINT_PTR hi)
{
	UINT_PTR a = LOWORD(l), b = HIWORD(l);
	if (m == WM_DDE_ACK || m == WM_DDE_ADVISE || m == WM_DDE_DATA || m == WM_DDE_POKE) { const UINT_PTR *p = GlobalLock((HGLOBAL)l); if (!p) return FALSE; a = p[0]; b = p[1]; GlobalUnlock((HGLOBAL)l); }
	else if (m == WM_DDE_EXECUTE) { a = 0; b = (UINT_PTR)l; }
	if (lo) *lo = a;
	if (hi) *hi = b;
	return TRUE;
}
EXPORT WINBOOL WINAPI FreeDDElParam(UINT m, LPARAM l) { if (m == WM_DDE_ACK || m == WM_DDE_ADVISE || m == WM_DDE_DATA || m == WM_DDE_POKE) return GlobalFree((HGLOBAL)l) == NULL; return TRUE; }
EXPORT LPARAM WINAPI ReuseDDElParam(LPARAM l, UINT in, UINT out, UINT_PTR lo, UINT_PTR hi) { FreeDDElParam(in, l); return PackDDElParam(out, lo, hi); }
static DWORD ddeinst;
EXPORT UINT WINAPI DdeInitializeW(LPDWORD i, PFNCALLBACK f, DWORD c, DWORD r) { UNUSED(f); UNUSED(c); UNUSED(r); if (!i) return DMLERR_INVALIDPARAMETER; if (!*i) *i = ++ddeinst; return DMLERR_NO_ERROR; }
EXPORT UINT WINAPI DdeInitializeA(LPDWORD i, PFNCALLBACK f, DWORD c, DWORD r) { return DdeInitializeW(i, f, c, r); }
EXPORT WINBOOL WINAPI DdeUninitialize(DWORD i) { UNUSED(i); return TRUE; }
EXPORT UINT WINAPI DdeGetLastError(DWORD i) { UNUSED(i); return DMLERR_NO_CONV_ESTABLISHED; }
EXPORT HSZ WINAPI DdeCreateStringHandleW(DWORD i, LPCWSTR s, int cp) { UNUSED(i); UNUSED(cp); return (HSZ)(ULONG_PTR)(s ? user_atom(s, TRUE) : 0); }
EXPORT HSZ WINAPI DdeCreateStringHandleA(DWORD i, LPCSTR s, int cp) { AUTOFREE WCHAR *w = s ? wide_of(CP_ACP, s, -1) : NULL; return DdeCreateStringHandleW(i, w, cp); }
EXPORT WINBOOL WINAPI DdeFreeStringHandle(DWORD i, HSZ h) { UNUSED(i); UNUSED(h); return TRUE; }
EXPORT WINBOOL WINAPI DdeKeepStringHandle(DWORD i, HSZ h) { UNUSED(i); UNUSED(h); return TRUE; }
EXPORT int WINAPI DdeCmpStringHandles(HSZ a, HSZ b) { return a == b ? 0 : a < b ? -1 : 1; }
EXPORT DWORD WINAPI DdeQueryStringW(DWORD i, HSZ h, LPWSTR b, DWORD n, int cp) { const WCHAR *s = user_atom_name((ATOM)(ULONG_PTR)h); UNUSED(i); UNUSED(cp); if (!s) return 0; if (b && n) wcs_copy(b, s, n); return (DWORD)wcslen(s); }
EXPORT DWORD WINAPI DdeQueryStringA(DWORD i, HSZ h, LPSTR b, DWORD n, int cp) { const WCHAR *s = user_atom_name((ATOM)(ULONG_PTR)h); UNUSED(i); UNUSED(cp); if (!s) return 0; AUTOFREE char *a = ansi_of(CP_ACP, s, -1); DWORD k = (DWORD)strlen(a); if (b && n) { k = min(k, n - 1); memcpy(b, a, k); b[k] = 0; } return k; }
EXPORT HDDEDATA WINAPI DdeNameService(DWORD i, HSZ a, HSZ b, UINT c) { UNUSED(i); UNUSED(a); UNUSED(b); UNUSED(c); return (HDDEDATA)1; }
EXPORT HCONV WINAPI DdeConnect(DWORD i, HSZ s, HSZ t, PCONVCONTEXT c) { UNUSED(i); UNUSED(s); UNUSED(t); UNUSED(c); return NULL; }
EXPORT HCONVLIST WINAPI DdeConnectList(DWORD i, HSZ s, HSZ t, HCONVLIST l, PCONVCONTEXT c) { UNUSED(i); UNUSED(s); UNUSED(t); UNUSED(l); UNUSED(c); return NULL; }
EXPORT WINBOOL WINAPI DdeDisconnect(HCONV c) { UNUSED(c); return FALSE; }
EXPORT WINBOOL WINAPI DdeDisconnectList(HCONVLIST c) { UNUSED(c); return FALSE; }
EXPORT HCONV WINAPI DdeQueryNextServer(HCONVLIST l, HCONV c) { UNUSED(l); UNUSED(c); return NULL; }
EXPORT UINT WINAPI DdeQueryConvInfo(HCONV c, DWORD i, PCONVINFO p) { UNUSED(c); UNUSED(i); UNUSED(p); return 0; }
EXPORT WINBOOL WINAPI DdeSetUserHandle(HCONV c, DWORD i, DWORD_PTR u) { UNUSED(c); UNUSED(i); UNUSED(u); return FALSE; }
EXPORT WINBOOL WINAPI DdeAbandonTransaction(DWORD i, HCONV c, DWORD t) { UNUSED(i); UNUSED(c); UNUSED(t); return FALSE; }
EXPORT WINBOOL WINAPI DdePostAdvise(DWORD i, HSZ a, HSZ b) { UNUSED(i); UNUSED(a); UNUSED(b); return TRUE; }
EXPORT WINBOOL WINAPI DdeEnableCallback(DWORD i, HCONV c, UINT n) { UNUSED(i); UNUSED(c); UNUSED(n); return TRUE; }
EXPORT HDDEDATA WINAPI DdeClientTransaction(LPBYTE d, DWORD n, HCONV c, HSZ s, UINT f, UINT t, DWORD ms, LPDWORD r) { UNUSED(d); UNUSED(n); UNUSED(c); UNUSED(s); UNUSED(f); UNUSED(t); UNUSED(ms); if (r) *r = 0; return NULL; }
EXPORT HDDEDATA WINAPI DdeCreateDataHandle(DWORD i, LPBYTE d, DWORD n, DWORD off, HSZ s, UINT f, UINT c)
{
	UNUSED(i); UNUSED(s); UNUSED(f); UNUSED(c);
	DWORD *p = mem_get((SIZE_T)n + off + 4);
	if (!p) return NULL;
	*p = n + off;
	if (d) memcpy((BYTE *)(p + 1) + off, d, n);
	return (HDDEDATA)p;
}
EXPORT DWORD WINAPI DdeGetData(HDDEDATA h, LPBYTE d, DWORD n, DWORD off) { const DWORD *p = (const DWORD *)h; if (!p) return 0; if (!d) return *p; n = off < *p ? min(n, *p - off) : 0; memcpy(d, (const BYTE *)(p + 1) + off, n); return n; }
EXPORT LPBYTE WINAPI DdeAccessData(HDDEDATA h, LPDWORD n) { DWORD *p = (DWORD *)h; if (!p) return NULL; if (n) *n = *p; return (LPBYTE)(p + 1); }
EXPORT WINBOOL WINAPI DdeUnaccessData(HDDEDATA h) { return h != NULL; }
EXPORT WINBOOL WINAPI DdeFreeDataHandle(HDDEDATA h) { if ((ULONG_PTR)h > 1) mem_put(h); return TRUE; }
EXPORT HDDEDATA WINAPI DdeAddData(HDDEDATA h, LPBYTE d, DWORD n, DWORD off) { DWORD *p = (DWORD *)h; if (!p) return NULL; if (n + off > *p) { p = mem_grow(p, (SIZE_T)n + off + 4); if (!p) return NULL; *p = n + off; } memcpy((BYTE *)(p + 1) + off, d, n); return (HDDEDATA)p; }
EXPORT WINBOOL WINAPI DdeImpersonateClient(HCONV c) { UNUSED(c); return FALSE; }
EXPORT WINBOOL WINAPI DdeSetQualityOfService(HWND h, const SECURITY_QUALITY_OF_SERVICE *a, PSECURITY_QUALITY_OF_SERVICE b) { UNUSED(h); UNUSED(a); UNUSED(b); return TRUE; }
EXPORT WINBOOL WINAPI ImpersonateDdeClientWindow(HWND a, HWND b) { UNUSED(a); UNUSED(b); return FALSE; }

void scrollbar_register(void), buttons_register(void), dialogs_register(void), edits_register(void), lists_register(void), combos_register(void), mdi_register(void);
void controls_register(void)
{
	menus_register();
	dialogs_register();
	buttons_register();
	scrollbar_register();
	edits_register();
	lists_register();
	combos_register();
	mdi_register();
}
