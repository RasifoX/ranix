/* SPDX-License-Identifier: EUPL-1.2 */
/* main.c: winmm.dll: loading, callbacks, texts, and old interfaces that have no devices here */
#include "mm.h"

HINSTANCE self;
struct snd snd;
BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID r) { UNUSED(r); if (why == DLL_PROCESS_ATTACH) { self = h; DisableThreadLibraryCalls(h); } return TRUE; }

BOOL snd_ready(void)
{
	static LONG state;
	static BOOL ok;
	if (InterlockedCompareExchange(&state, 1, 0) == 0) {
		HMODULE m = LoadLibraryW(L"mmdevapi.dll");
		static const struct { void *at; const char *name; } f[] = { { &snd.there, "SndRtxThere" }, { &snd.name, "SndRtxName" }, { &snd.format, "SndRtxFormat" }, { &snd.lock, "SndRtxLock" }, { &snd.start, "SndRtxStart" }, { &snd.stop, "SndRtxStop" }, { &snd.mixed, "SndRtxMixed" },
			{ &snd.heard, "SndRtxHeard" }, { &snd.copen, "SndRtxConvOpen" }, { &snd.cclose, "SndRtxConvClose" }, { &snd.creset, "SndRtxConvReset" }, { &snd.cneed, "SndRtxConvNeed" }, { &snd.cmix, "SndRtxConvMix" }, { &snd.ctake, "SndRtxConvTake" } };
		BOOL all = m != NULL;
		for (int i = 0; i < COUNT(f) && all; i++) all = (*(FARPROC *)f[i].at = GetProcAddress(m, f[i].name)) != NULL;
		ok = all;
		InterlockedExchange(&state, 2);
	}
	while (InterlockedCompareExchange(&state, 2, 2) == 1) Sleep(1);
	return ok;
}

/* ---- callbacks ----------------------------------------------------------------------------------------------------------- */

struct note { struct call c; HANDLE h; UINT msg; DWORD_PTR a, b; };
static struct { CRITICAL_SECTION lock; HANDLE wake, idle; struct note *q; int cap, head, n; DWORD tid; BOOL busy; } line = { .lock = { .DebugInfo = (void *)-1, .LockCount = -1 } };

static DWORD WINAPI caller(void *arg)
{
	UNUSED(arg);
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
	for (;;) {
		struct note k;
		EnterCriticalSection(&line.lock);
		BOOL any = line.n > 0;
		if (any) { k = line.q[line.head]; line.head = (line.head + 1) % line.cap; line.n--; line.busy = TRUE; } else { line.busy = FALSE; SetEvent(line.idle); }
		LeaveCriticalSection(&line.lock);
		if (any) ((void (CALLBACK *)(HANDLE, UINT, DWORD_PTR, DWORD_PTR, DWORD_PTR))k.c.fn)(k.h, k.msg, k.c.inst, k.a, k.b);
		else WaitForSingleObject(line.wake, INFINITE);
	}
	return 0;
}
void call_program(const struct call *c, HANDLE h, UINT msg, DWORD_PTR a, DWORD_PTR b)
{
	if (!c->fn) return;
	switch (c->kind & CALLBACK_TYPEMASK) {
	case CALLBACK_WINDOW: PostMessageW((HWND)c->fn, msg, (WPARAM)h, (LPARAM)a); return;
	case CALLBACK_THREAD: PostThreadMessageW((DWORD)c->fn, msg, (WPARAM)h, (LPARAM)a); return;
	case CALLBACK_EVENT: SetEvent((HANDLE)c->fn); return;
	case CALLBACK_FUNCTION: break;
	default: return;
	}
	EnterCriticalSection(&line.lock);
	if (!line.tid) {
		line.wake = CreateEventW(NULL, FALSE, FALSE, NULL);
		line.idle = CreateEventW(NULL, TRUE, TRUE, NULL);
		HANDLE t = CreateThread(NULL, 0, caller, NULL, 0, &line.tid);
		if (t) CloseHandle(t);
	}
	if (line.n == line.cap) {
		int k = line.cap ? line.cap * 2 : 64;
		struct note *q = mem_get((SIZE_T)k * sizeof *q);
		if (!q) { LeaveCriticalSection(&line.lock); return; }
		for (int i = 0; i < line.n; i++) q[i] = line.q[(line.head + i) % line.cap];
		mem_put(line.q);
		line.q = q; line.cap = k; line.head = 0;
	}
	line.q[(line.head + line.n++) % line.cap] = (struct note){ *c, h, msg, a, b };
	ResetEvent(line.idle);
	SetEvent(line.wake);
	LeaveCriticalSection(&line.lock);
}
void call_wait(void) { if (line.tid && GetCurrentThreadId() != line.tid) WaitForSingleObject(line.idle, 1000); }
BOOL call_ok(DWORD_PTR fn, DWORD f)
{
	DWORD t = f & CALLBACK_TYPEMASK;
	if (t == CALLBACK_NULL) return TRUE;
	if (t == CALLBACK_WINDOW) return !fn || IsWindow((HWND)fn);
	return (t == CALLBACK_THREAD || t == CALLBACK_FUNCTION || t == CALLBACK_EVENT) && fn;
}

/* ---- texts ------------------------------------------------------------------------------------------------------------------- */

MMRESULT error_text(MMRESULT e, WCHAR *t, UINT n, UINT kind)
{
	static const WCHAR *const base[] = { L"The specified command was carried out.", L"Undefined external error.", L"A device ID has been used that is out of range for your system.", L"The driver was not enabled.", L"The specified device is already in use. Wait until it is free, and then try again.",
		L"The specified device handle is invalid.", L"There is no driver installed on your system.", L"Not enough memory available for this task. Quit one or more applications to increase available memory, and then try again.", L"This function is not supported. Use the Capabilities function to determine which functions and messages the driver supports.",
		L"An error number was specified that is not defined in the system.", L"An invalid flag was passed to a system function.", L"An invalid parameter was passed to a system function.", L"The specified device handle is being used simultaneously by another thread (eg: callback). Wait a moment, and then try again.",
		L"The specified alias was not found.", L"Bad registry database.", L"The specified registry key was not found.", L"The registry could not be opened or could not be read.", L"The registry could not be written to.", L"The specified registry key could not be deleted.", L"The specified registry key value could not be found.", L"The driver did not call back.", L"More data to follow." };
	static const WCHAR *const wave[] = { L"The specified format is not supported or cannot be translated. Use the Capabilities function to determine the supported formats.", L"Cannot perform this operation while media data is still playing. Reset the device, or wait until the data is finished playing.",
		L"The wave header was not prepared. Use the Prepare function to prepare the header, and then try again.", L"Cannot open the device without using the WAVE_ALLOWSYNC flag. Use the flag, and then try again." };
	static const WCHAR *const midi[] = { L"The MIDI header was not prepared. Use the Prepare function to prepare the header, and then try again.", L"Cannot perform this operation while media data is still playing. Reset the device, or wait until the data is finished playing.", L"A MIDI map was not found. There may be a problem with the driver, or the MIDIMAP.CFG file may be corrupt or missing.",
		L"The port is transmitting data to the device. Wait until the data has been transmitted, and then try again.", L"The current MIDI Mapper setup refers to a MIDI device that is not installed on the system.", L"The current MIDI setup is damaged.", L"The MIDI stream is not open in the right mode.", L"The operation is not possible with an open device." };
	if (!t) return MMSYSERR_INVALPARAM;
	const WCHAR *s = e < COUNT(base) ? base[e] : !kind && e >= WAVERR_BASE && e - WAVERR_BASE < COUNT(wave) ? wave[e - WAVERR_BASE] : kind && e >= MIDIERR_BASE && e - MIDIERR_BASE < COUNT(midi) ? midi[e - MIDIERR_BASE] : NULL;
	if (!s) return MMSYSERR_BADERRNUM;
	wcs_copy(t, s, n);
	return MMSYSERR_NOERROR;
}

BYTE *file_bytes(const WCHAR *name, SIZE_T *n)
{
	HANDLE h = CreateFileW(name, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
	LARGE_INTEGER s;
	DWORD k = 0;
	BYTE *b = NULL;
	if (h == INVALID_HANDLE_VALUE) return NULL;
	if (GetFileSizeEx(h, &s) && s.QuadPart > 0 && s.QuadPart < 1ll << 30 && (b = mem_raw((SIZE_T)s.QuadPart)) && (!ReadFile(h, b, (DWORD)s.QuadPart, &k, NULL) || k != (DWORD)s.QuadPart)) { mem_put(b); b = NULL; }
	CloseHandle(h);
	*n = k;
	return b;
}
BOOL wave_parse(const BYTE *p, SIZE_T n, const WAVEFORMATEX **f, const BYTE **data, SIZE_T *len)
{
	SIZE_T at = 12;
	*f = NULL;
	*data = NULL;
	if (n < 12 || memcmp(p, "RIFF", 4) || memcmp(p + 8, "WAVE", 4)) return FALSE;
	while (at + 8 <= n) {
		DWORD k;
		memcpy(&k, p + at + 4, 4);
		SIZE_T left = n - at - 8;
		if (!memcmp(p + at, "fmt ", 4) && k >= 16 && k <= left) *f = (const WAVEFORMATEX *)(p + at + 8);
		if (!memcmp(p + at, "data", 4)) { *data = p + at + 8; *len = k < left ? k : left; break; }
		if (k > left) break;
		at += 8 + k + (k & 1);
	}
	return *f && *data;
}

EXPORT UINT WINAPI mmsystemGetVersion(void) { return 0x30a; }

/* ---- interfaces of old sound cards: nothing there -------------------------------------------------------------------------------- */

EXPORT UINT WINAPI auxGetNumDevs(void) { return 0; }
EXPORT MMRESULT WINAPI auxGetDevCapsW(UINT_PTR d, LPAUXCAPSW c, UINT n) { UNUSED(d); UNUSED(c); UNUSED(n); return MMSYSERR_BADDEVICEID; }
EXPORT MMRESULT WINAPI auxGetDevCapsA(UINT_PTR d, LPAUXCAPSA c, UINT n) { UNUSED(d); UNUSED(c); UNUSED(n); return MMSYSERR_BADDEVICEID; }
EXPORT MMRESULT WINAPI auxSetVolume(UINT d, DWORD v) { UNUSED(d); UNUSED(v); return MMSYSERR_BADDEVICEID; }
EXPORT MMRESULT WINAPI auxGetVolume(UINT d, LPDWORD v) { UNUSED(d); UNUSED(v); return MMSYSERR_BADDEVICEID; }
EXPORT MMRESULT WINAPI auxOutMessage(UINT d, UINT m, DWORD_PTR a, DWORD_PTR b) { UNUSED(d); UNUSED(m); UNUSED(a); UNUSED(b); return MMSYSERR_BADDEVICEID; }
EXPORT UINT WINAPI mixerGetNumDevs(void) { return 0; }
EXPORT MMRESULT WINAPI mixerGetDevCapsW(UINT_PTR d, LPMIXERCAPSW c, UINT n) { UNUSED(d); UNUSED(c); UNUSED(n); return MMSYSERR_BADDEVICEID; }
EXPORT MMRESULT WINAPI mixerGetDevCapsA(UINT_PTR d, LPMIXERCAPSA c, UINT n) { UNUSED(d); UNUSED(c); UNUSED(n); return MMSYSERR_BADDEVICEID; }
EXPORT MMRESULT WINAPI mixerOpen(LPHMIXER h, UINT d, DWORD_PTR c, DWORD_PTR i, DWORD f) { UNUSED(d); UNUSED(c); UNUSED(i); UNUSED(f); if (h) *h = NULL; return MMSYSERR_BADDEVICEID; }
EXPORT MMRESULT WINAPI mixerClose(HMIXER h) { UNUSED(h); return MMSYSERR_INVALHANDLE; }
EXPORT DWORD WINAPI mixerMessage(HMIXER h, UINT m, DWORD_PTR a, DWORD_PTR b) { UNUSED(h); UNUSED(m); UNUSED(a); UNUSED(b); return MMSYSERR_INVALHANDLE; }
EXPORT MMRESULT WINAPI mixerGetID(HMIXEROBJ h, UINT *d, DWORD f) { UNUSED(h); UNUSED(f); if (d) *d = (UINT)-1; return MMSYSERR_NODRIVER; }
EXPORT MMRESULT WINAPI mixerGetLineInfoW(HMIXEROBJ h, LPMIXERLINEW l, DWORD f) { UNUSED(h); UNUSED(l); UNUSED(f); return MMSYSERR_BADDEVICEID; }
EXPORT MMRESULT WINAPI mixerGetLineInfoA(HMIXEROBJ h, LPMIXERLINEA l, DWORD f) { UNUSED(h); UNUSED(l); UNUSED(f); return MMSYSERR_BADDEVICEID; }
EXPORT MMRESULT WINAPI mixerGetLineControlsW(HMIXEROBJ h, LPMIXERLINECONTROLSW l, DWORD f) { UNUSED(h); UNUSED(l); UNUSED(f); return MMSYSERR_BADDEVICEID; }
EXPORT MMRESULT WINAPI mixerGetLineControlsA(HMIXEROBJ h, LPMIXERLINECONTROLSA l, DWORD f) { UNUSED(h); UNUSED(l); UNUSED(f); return MMSYSERR_BADDEVICEID; }
EXPORT MMRESULT WINAPI mixerGetControlDetailsW(HMIXEROBJ h, LPMIXERCONTROLDETAILS d, DWORD f) { UNUSED(h); UNUSED(d); UNUSED(f); return MMSYSERR_BADDEVICEID; }
EXPORT MMRESULT WINAPI mixerGetControlDetailsA(HMIXEROBJ h, LPMIXERCONTROLDETAILS d, DWORD f) { UNUSED(h); UNUSED(d); UNUSED(f); return MMSYSERR_BADDEVICEID; }
EXPORT MMRESULT WINAPI mixerSetControlDetails(HMIXEROBJ h, LPMIXERCONTROLDETAILS d, DWORD f) { UNUSED(h); UNUSED(d); UNUSED(f); return MMSYSERR_BADDEVICEID; }

/* ---- installable drivers: there are none ------------------------------------------------------------------------------------------ */

EXPORT HDRVR WINAPI OpenDriver(LPCWSTR n, LPCWSTR s, LPARAM l) { UNUSED(n); UNUSED(s); UNUSED(l); return NULL; }
EXPORT HDRVR WINAPI OpenDriverA(LPCSTR n, LPCSTR s, LPARAM l) { UNUSED(n); UNUSED(s); UNUSED(l); return NULL; }
EXPORT LRESULT WINAPI CloseDriver(HDRVR h, LPARAM a, LPARAM b) { UNUSED(h); UNUSED(a); UNUSED(b); return 0; }
EXPORT LRESULT WINAPI SendDriverMessage(HDRVR h, UINT m, LPARAM a, LPARAM b) { UNUSED(h); UNUSED(m); UNUSED(a); UNUSED(b); return 0; }
EXPORT HMODULE WINAPI GetDriverModuleHandle(HDRVR h) { UNUSED(h); return NULL; }
EXPORT HMODULE WINAPI DrvGetModuleHandle(HDRVR h) { UNUSED(h); return NULL; }
EXPORT LRESULT WINAPI DefDriverProc(DWORD_PTR id, HDRVR h, UINT m, LPARAM a, LPARAM b) { UNUSED(id); UNUSED(h); UNUSED(a); UNUSED(b); return m == DRV_LOAD || m == DRV_FREE || m == DRV_ENABLE || m == DRV_DISABLE ? 1 : 0; }
EXPORT WINBOOL WINAPI DriverCallback(DWORD_PTR fn, DWORD f, HDRVR h, DWORD m, DWORD_PTR u, DWORD_PTR a, DWORD_PTR b) { struct call c = { f << 16, fn, u }; if (!fn) return FALSE; call_program(&c, h, m, a, b); return TRUE; }
