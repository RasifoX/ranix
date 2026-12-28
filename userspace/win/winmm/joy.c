/* SPDX-License-Identifier: EUPL-1.2 */
/* joy.c: the oldest way to ask a joystick */
#include "mm.h"
#include "rxpad.h"

static const rx_pad_t *pads(void)
{
	static LONG tried;
	static const rx_pad_t *p;
	if (!InterlockedCompareExchange(&tried, 1, 0)) { PVOID l = RtxUnixOpen("win_pad.so"); const rx_pad_t *(RX_SYSV *get)(void) = NULL; if (l) UNIXSYM(l, get, "rx_pad"); if (get) p = get(); InterlockedExchange(&tried, 2); }
	while (InterlockedCompareExchange(&tried, 2, 2) == 1) Sleep(1);
	return p;
}
static struct { UINT threshold; HWND owner; UINT_PTR timer; DWORD buttons, x, y; } st[2];
EXPORT UINT WINAPI joyGetNumDevs(void) { return RXPAD_SLOTS; }
EXPORT MMRESULT WINAPI joyGetDevCapsW(UINT_PTR id, LPJOYCAPSW c, UINT n)
{
	rx_padinfo i;
	JOYCAPSW t = { 0 };
	if (!c || n < offsetof(JOYCAPSW, wCaps)) return JOYERR_PARMS;
	if ((UINT)id == (UINT)-1) { memset(c, 0, n); return JOYERR_NOERROR; }
	if (id >= RXPAD_SLOTS || !pads() || !pads()->info((int)id, &i)) return JOYERR_PARMS;
	t.wMid = i.vendor;
	t.wPid = i.product;
	MultiByteToWideChar(CP_UTF8, 0, i.name, -1, t.szPname, MAXPNAMELEN);
	t.szPname[MAXPNAMELEN - 1] = 0;
	t.wXmax = t.wYmax = t.wZmax = t.wRmax = t.wUmax = t.wVmax = 65535;
	t.wNumButtons = i.buttons;
	t.wPeriodMin = 10;
	t.wPeriodMax = 1000;
	t.wMaxAxes = 6;
	t.wNumAxes = (UINT)__builtin_popcount(i.axes);
	t.wMaxButtons = 32;
	t.wCaps = (i.axes & 1 << RXA_Z ? JOYCAPS_HASZ : 0) | (i.axes & 1 << RXA_RZ ? JOYCAPS_HASR : 0) | (i.axes & 1 << RXA_RX ? JOYCAPS_HASU : 0) | (i.axes & 1 << RXA_RY ? JOYCAPS_HASV : 0) | (i.hats ? JOYCAPS_HASPOV | JOYCAPS_POV4DIR : 0);
	wcscpy(t.szRegKey, L"DINPUT.DLL");
	memcpy(c, &t, min(n, sizeof t));
	return JOYERR_NOERROR;
}
EXPORT MMRESULT WINAPI joyGetDevCapsA(UINT_PTR id, LPJOYCAPSA c, UINT n)
{
	JOYCAPSW w;
	JOYCAPSA t = { 0 };
	if (!c) return JOYERR_PARMS;
	MMRESULT r = joyGetDevCapsW(id, &w, sizeof w);
	if (r) return r;
	t.wMid = w.wMid; t.wPid = w.wPid;
	WideCharToMultiByte(CP_ACP, 0, w.szPname, -1, t.szPname, MAXPNAMELEN, NULL, NULL);
	memcpy(&t.wXmin, &w.wXmin, offsetof(JOYCAPSA, szRegKey) - offsetof(JOYCAPSA, wXmin));
	WideCharToMultiByte(CP_ACP, 0, w.szRegKey, -1, t.szRegKey, MAXPNAMELEN, NULL, NULL);
	memcpy(c, &t, min(n, sizeof t));
	return JOYERR_NOERROR;
}
EXPORT MMRESULT WINAPI joyGetPosEx(UINT id, LPJOYINFOEX o)
{
	rx_padstate s;
	if (!o || o->dwSize < sizeof *o || id >= RXPAD_SLOTS) return JOYERR_PARMS;
	if (!pads() || !pads()->state((int)id, &s)) return JOYERR_UNPLUGGED;
	#define V(a) ((DWORD)(s.axis[a] + 32768))
	o->dwXpos = V(RXA_X); o->dwYpos = V(RXA_Y); o->dwZpos = V(RXA_Z); o->dwRpos = V(RXA_RZ); o->dwUpos = V(RXA_RX); o->dwVpos = V(RXA_RY);
	o->dwButtons = s.buttons;
	o->dwButtonNumber = (DWORD)__builtin_popcount(s.buttons);
	o->dwPOV = s.hat[0] < 0 ? JOY_POVCENTERED : (DWORD)s.hat[0];
	return JOYERR_NOERROR;
}
EXPORT MMRESULT WINAPI joyGetPos(UINT id, LPJOYINFO o)
{
	JOYINFOEX x = { .dwSize = sizeof x, .dwFlags = JOY_RETURNALL };
	if (!o) return JOYERR_PARMS;
	MMRESULT r = joyGetPosEx(id, &x);
	if (r) return r;
	o->wXpos = x.dwXpos; o->wYpos = x.dwYpos; o->wZpos = x.dwZpos; o->wButtons = x.dwButtons & 15;
	return JOYERR_NOERROR;
}
EXPORT MMRESULT WINAPI joyGetThreshold(UINT id, LPUINT t) { if (id > 1 || !t) return JOYERR_PARMS; *t = st[id].threshold; return JOYERR_NOERROR; }
EXPORT MMRESULT WINAPI joySetThreshold(UINT id, UINT t) { if (id > 1) return JOYERR_PARMS; st[id].threshold = t; return JOYERR_NOERROR; }
static void CALLBACK poll(HWND w, UINT m, UINT_PTR t, DWORD now)
{
	JOYINFO i;
	UNUSED(m); UNUSED(now);
	int id = st[0].timer == t ? 0 : 1;
	if (joyGetPos((UINT)id, &i)) return;
	DWORD ch = i.wButtons ^ st[id].buttons;
	LPARAM at = MAKELPARAM(i.wXpos, i.wYpos);
	for (DWORD b = 1; b < 16; b <<= 1) if (ch & b) PostMessageW(w, i.wButtons & b ? MM_JOY1BUTTONDOWN + (UINT)id : MM_JOY1BUTTONUP + (UINT)id, i.wButtons | b << 8, at);
	if ((DWORD)abs((int)i.wXpos - (int)st[id].x) > st[id].threshold || (DWORD)abs((int)i.wYpos - (int)st[id].y) > st[id].threshold) PostMessageW(w, MM_JOY1MOVE + (UINT)id, i.wButtons, at);
	st[id].buttons = i.wButtons; st[id].x = i.wXpos; st[id].y = i.wYpos;
}
EXPORT MMRESULT WINAPI joySetCapture(HWND w, UINT id, UINT ms, WINBOOL ch) { JOYINFO i; UNUSED(ch); if (id > 1 || !IsWindow(w)) return JOYERR_PARMS; if (joyGetPos(id, &i)) return JOYERR_UNPLUGGED; if (st[id].owner) return JOYERR_NOCANDO; st[id].owner = w; st[id].timer = SetTimer(w, 0x7a00 + id, ms, poll); return st[id].timer ? JOYERR_NOERROR : JOYERR_NOCANDO; }
EXPORT MMRESULT WINAPI joyReleaseCapture(UINT id) { if (id > 1) return JOYERR_PARMS; if (st[id].owner) { KillTimer(st[id].owner, st[id].timer); st[id].owner = NULL; } return JOYERR_NOERROR; }
EXPORT MMRESULT WINAPI joyConfigChanged(DWORD f) { UNUSED(f); return JOYERR_NOERROR; }
