/* SPDX-License-Identifier: EUPL-1.2 */
/* g_sound.c: plays tones by way of winmm and WASAPI. Run with RXWIN_SOUND=file:out.wav; the file is compared outside. */
#define COBJMACROS
#include "gtest.h"
#include <mmsystem.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>

static int called;
static void CALLBACK told(HWAVEOUT h, UINT m, DWORD_PTR i, DWORD_PTR a, DWORD_PTR b) { (void)h; (void)a; (void)b; if (m == WOM_DONE) InterlockedIncrement((LONG *)i); }
/* a triangle wave: no sine without a C runtime */
static short tri(unsigned i, unsigned rate, unsigned hz) { unsigned p = (unsigned)((unsigned long long)i * hz * 4096 / rate) & 4095; int v = p < 2048 ? (int)p - 1024 : 3072 - (int)p; return (short)(v * 8); }

static void timers(void);
static LONG ticks;
static void CALLBACK tick(UINT id, UINT m, DWORD_PTR u, DWORD_PTR a, DWORD_PTR b) { (void)id; (void)m; (void)u; (void)a; (void)b; InterlockedIncrement(&ticks); }
static void timers(void)
{
	DWORD t = timeGetTime();
	timeBeginPeriod(1);
	MMRESULT id = timeSetEvent(5, 0, tick, 0, TIME_PERIODIC | TIME_KILL_SYNCHRONOUS);
	Sleep(200);
	CHECK(timeKillEvent(id) == TIMERR_NOERROR, "timer ends");
	LONG n = ticks;
	Sleep(30);
	CHECK(n >= 34 && n <= 42, "200 ms have %d periods of 5 ms", (int)n);
	CHECK(ticks == n, "nothing after the end");
	DWORD d = timeGetTime() - t;
	CHECK(d >= 228 && d < 300, "clock: %u ms", (unsigned)d);
}
static void winmm(unsigned rate, unsigned bits, unsigned ch)
{
	WAVEFORMATEX f = { WAVE_FORMAT_PCM, (WORD)ch, rate, rate * ch * bits / 8, (WORD)(ch * bits / 8), (WORD)bits, 0 };
	static BYTE b[4][96000];
	WAVEHDR h[4];
	HWAVEOUT o;
	called = 0;
	MMRESULT r = waveOutOpen(&o, WAVE_MAPPER, &f, (DWORD_PTR)told, (DWORD_PTR)&called, CALLBACK_FUNCTION);
	CHECK(!r, "waveOutOpen %u Hz %u bits: %u", rate, bits, r);
	if (r) return;
	unsigned n = rate / 10, at = 0;
	for (int k = 0; k < 4; k++) {
		for (unsigned i = 0; i < n; i++, at++) for (unsigned c = 0; c < ch; c++) { short v = tri(at, rate, 441); if (bits == 16) ((short *)b[k])[i * ch + c] = v; else b[k][i * ch + c] = (BYTE)((v >> 8) + 128); }
		h[k] = (WAVEHDR){ .lpData = (LPSTR)b[k], .dwBufferLength = n * f.nBlockAlign };
		waveOutPrepareHeader(o, &h[k], sizeof h[k]);
	}
	DWORD t = timeGetTime();
	for (int k = 0; k < 4; k++) CHECK(!waveOutWrite(o, &h[k], sizeof h[k]), "write %d", k);
	CHECK(waveOutClose(o) == WAVERR_STILLPLAYING, "close while it plays");
	while (called < 4 && timeGetTime() - t < 3000) Sleep(5);
	t = timeGetTime() - t;
	CHECK(called == 4 && t > 330 && t < 600, "4 buffers of 100 ms came back after %u ms (%d)", (unsigned)t, called);
	Sleep(100);
	MMTIME p = { .wType = TIME_SAMPLES };
	waveOutGetPosition(o, &p, sizeof p);
	CHECK(p.u.sample == n * 4, "position %u of %u", (unsigned)p.u.sample, n * 4);
	for (int k = 0; k < 4; k++) waveOutUnprepareHeader(o, &h[k], sizeof h[k]);
	CHECK(!waveOutClose(o), "close");
}
static void wasapi(void)
{
	IMMDeviceEnumerator *e;
	IMMDevice *d;
	IAudioClient *c;
	IAudioRenderClient *r;
	IAudioClock *k;
	WAVEFORMATEX *f;
	HRESULT (WINAPI *init)(LPVOID, DWORD) = (void *)GetProcAddress(LoadLibraryW(L"ole32.dll"), "CoInitializeEx");
	HRESULT (WINAPI *make)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID *) = (void *)GetProcAddress(LoadLibraryW(L"ole32.dll"), "CoCreateInstance");
	init(NULL, 0);
	HRESULT x = make(&CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &IID_IMMDeviceEnumerator, (void **)&e);
	CHECK(x == S_OK, "enumerator %08x", (unsigned)x);
	if (x) return;
	CHECK((x = IMMDeviceEnumerator_GetDefaultAudioEndpoint(e, eRender, eConsole, &d)) == S_OK, "endpoint %08x", (unsigned)x);
	CHECK((x = IMMDevice_Activate(d, &IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&c)) == S_OK, "client %08x", (unsigned)x);
	CHECK((x = IAudioClient_GetMixFormat(c, &f)) == S_OK && f->nSamplesPerSec == 48000 && f->wBitsPerSample == 32, "mix format %08x", (unsigned)x);
	CHECK((x = IAudioClient_Initialize(c, AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 0, 0, f, NULL)) == S_OK, "init %08x", (unsigned)x);
	HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
	UINT32 cap, pad, at = 0;
	IAudioClient_SetEventHandle(c, ev);
	IAudioClient_GetBufferSize(c, &cap);
	CHECK(cap >= 960 && cap < 4800, "buffer of %u frames", (unsigned)cap);
	CHECK(IAudioClient_GetService(c, &IID_IAudioRenderClient, (void **)&r) == S_OK, "render service");
	CHECK(IAudioClient_GetService(c, &IID_IAudioClock, (void **)&k) == S_OK, "clock service");
	CHECK(IAudioClient_Start(c) == S_OK, "start");
	int waits = 0;
	DWORD t = timeGetTime();
	while (at < 24000 && WaitForSingleObject(ev, 1000) == WAIT_OBJECT_0) {
		BYTE *p;
		waits++;
		IAudioClient_GetCurrentPadding(c, &pad);
		UINT32 n = cap - pad;
		if (n > 24000 - at) n = 24000 - at;
		if (!n) continue;
		if (IAudioRenderClient_GetBuffer(r, n, &p) != S_OK) { CHECK(0, "GetBuffer"); break; }
		for (UINT32 i = 0; i < n; i++, at++) { float v = tri(at, 48000, 441) / 32768.f; ((float *)p)[2 * i] = v; ((float *)p)[2 * i + 1] = v; }
		IAudioRenderClient_ReleaseBuffer(r, n, 0);
	}
	t = timeGetTime() - t;
	CHECK(t > 420 && t < 700, "half a second took %u ms, %d events", (unsigned)t, waits);
	Sleep(150);
	UINT64 pos, hz;
	IAudioClock_GetFrequency(k, &hz);
	IAudioClock_GetPosition(k, &pos, NULL);
	CHECK(pos * 1000 / hz == 500, "clock says %u ms", (unsigned)(pos * 1000 / hz));
	CHECK(IAudioClient_Stop(c) == S_OK, "stop");
	IAudioClock_Release(k);
	IAudioRenderClient_Release(r);
	CHECK(IAudioClient_Release(c) == 0, "client is gone");
}
void start(void)
{
	timers();
	winmm(44100, 16, 2);
	winmm(48000, 16, 2);
	winmm(11025, 8, 1);
	wasapi();
	/* 96000 frames of silence between nothing: the last sound has gone out */
	Sleep(200);
	done("g_sound");
}
