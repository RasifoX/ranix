/* SPDX-License-Identifier: EUPL-1.2 */
/* wave.c: waveOut and waveIn: a queue of the program's buffers that the sound thread plays or fills */
#include "mm.h"

struct wave {
	DWORD magic;
	int dir;
	struct call cb;
	SNDSRC src;
	SNDCONV conv;
	int rate, bytes;
	WAVEHDR *first, *last;                  /* chained by lpNext */
	WAVEHDR *cur;                           /* being played or filled; buffers of a loop stay before it until the loop is over */
	DWORD at;                               /* bytes of it that are done */
	WAVEHDR *loop;                          /* where the loop starts */
	DWORD loops;
	BOOL run;
	UINT64 frames;                          /* played or recorded since the last reset */
	LONG64 mark;
	double heard;
	DWORD vol;
	UINT id;
};
#define MAGIC(d) ((d) == DOUT ? 0x54554f57u : 0x4e494f57u)
#define W(s) ((struct wave *)((char *)(s) - offsetof(struct wave, src)))
static struct wave *get(HANDLE h, int dir) { struct wave *w = (struct wave *)h; return w && !((ULONG_PTR)h & 7) && (ULONG_PTR)h > 0xffff && w->magic == MAGIC(dir) ? w : NULL; }
static UINT devices(int dir) { return snd_ready() && snd.there(dir) ? 1 : 0; }

/* the first buffer has been used; in the sound thread or with its lock */
static void finish(struct wave *w)
{
	WAVEHDR *h = w->first;
	w->first = h->lpNext;
	if (!w->first) w->last = NULL;
	h->lpNext = NULL;
	h->dwFlags = (h->dwFlags & ~(DWORD)WHDR_INQUEUE) | WHDR_DONE;
	call_program(&w->cb, w, w->dir == DOUT ? WOM_DONE : WIM_DATA, (DWORD_PTR)h, 0);
}

/* ---- in the sound thread ------------------------------------------------------------------------------------------------------ */

/* the buffer after h, round a loop */
static WAVEHDR *after(struct wave *w, WAVEHDR *h)
{
	if (h->dwFlags & WHDR_BEGINLOOP && !w->loop) { w->loop = h; w->loops = h->dwLoops; }
	if (w->loop && h->dwFlags & WHDR_ENDLOOP) { if (w->loops > 1) { w->loops--; return w->loop; } w->loop = NULL; }
	return h->lpNext;
}
static void play(SNDSRC *s, float *mix, int n, int ch, int rate)
{
	struct wave *w = W(s);
	int done = 0;
	UINT64 was = w->frames;
	UNUSED(rate);
	while (done < n && w->cur) {
		WAVEHDR *h = w->cur;
		DWORD len = h->dwBufferLength / (DWORD)w->bytes * (DWORD)w->bytes;
		int need = snd.cneed(&w->conv, n - done), k = (int)min((DWORD)need, (len - min(w->at, len)) / (DWORD)w->bytes);
		done += snd.cmix(&w->conv, h->lpData + w->at, k, mix + done * ch, n - done);
		w->at += (DWORD)(k * w->bytes);
		w->frames += (UINT64)k;
		if (w->at < len) continue;
		w->cur = after(w, h);
		w->at = 0;
		if (!w->loop) while (w->first && w->first != w->cur) finish(w);
	}
	if (w->frames != was) w->mark = snd.mixed(DOUT) - n + done;
}
static void record(SNDSRC *s, float *p, int n, int ch, int rate)
{
	struct wave *w = W(s);
	UNUSED(ch); UNUSED(rate);
	BOOL given = FALSE;
	while (w->first) {
		WAVEHDR *h = w->first;
		int room = (int)((h->dwBufferLength - h->dwBytesRecorded) / (DWORD)w->bytes), k = snd.ctake(&w->conv, p, given ? 0 : n, h->lpData + h->dwBytesRecorded, room);
		given = TRUE;
		h->dwBytesRecorded += (DWORD)(k * w->bytes);
		w->frames += (UINT64)k;
		if (k < room) break;
		w->cur = NULL;
		finish(w);
	}
	/* no buffer: it is lost, but time goes on */
	if (!given) { BYTE t[2048]; int k, step = (int)sizeof t / w->bytes; for (BOOL in = FALSE; ; in = TRUE) { k = snd.ctake(&w->conv, p, in ? 0 : n, t, step); w->frames += (UINT64)k; if (k < step) break; } }
}

/* ---- both directions ------------------------------------------------------------------------------------------------------------ */

static MMRESULT open_wave(HANDLE *o, UINT id, LPCWAVEFORMATEX f, DWORD_PTR cb, DWORD_PTR inst, DWORD fl, int dir)
{
	SNDCONV t;
	WAVEFORMATEX plain;
	if (id != WAVE_MAPPER && id >= devices(dir)) return MMSYSERR_BADDEVICEID;
	if (!devices(dir)) return MMSYSERR_BADDEVICEID;
	if (!f) return MMSYSERR_INVALPARAM;
	/* PCM formats may come as PCMWAVEFORMAT, without cbSize */
	if (f->wFormatTag == WAVE_FORMAT_PCM) { memcpy(&plain, f, 16); plain.cbSize = 0; f = &plain; }
	if (!snd.copen(&t, f, dir)) return WAVERR_BADFORMAT;
	if (fl & WAVE_FORMAT_QUERY) { snd.cclose(&t); return MMSYSERR_NOERROR; }
	if (!o || !call_ok(cb, fl)) { snd.cclose(&t); return o ? MMSYSERR_INVALFLAG : MMSYSERR_INVALPARAM; }
	struct wave *w = mem_get(sizeof *w);
	if (!w) { snd.cclose(&t); return MMSYSERR_NOMEM; }
	w->magic = MAGIC(dir);
	w->dir = dir;
	w->cb = (struct call){ fl & CALLBACK_TYPEMASK, cb, inst };
	w->conv = t;
	w->rate = (int)f->nSamplesPerSec;
	w->bytes = f->nBlockAlign;
	w->src.period = dir == DOUT ? play : record;
	w->vol = 0xffffffff;
	w->run = dir == DOUT;
	*o = w;
	call_program(&w->cb, w, dir == DOUT ? WOM_OPEN : WIM_OPEN, 0, 0);
	return MMSYSERR_NOERROR;
}
static void flush(struct wave *w)
{
	/* what waits goes back to the program */
	snd.lock(w->dir, TRUE);
	w->loop = NULL;
	w->cur = NULL;
	w->at = 0;
	while (w->first) finish(w);
	w->frames = 0;
	w->mark = 0;
	w->heard = 0;
	snd.creset(&w->conv);
	snd.lock(w->dir, FALSE);
}
static MMRESULT close_wave(HANDLE h, int dir)
{
	struct wave *w = get(h, dir);
	if (!w) return MMSYSERR_INVALHANDLE;
	if (w->first) return WAVERR_STILLPLAYING;
	snd.stop(dir, &w->src);
	call_wait();
	w->magic = 0;
	call_program(&w->cb, w, dir == DOUT ? WOM_CLOSE : WIM_CLOSE, 0, 0);
	if ((w->cb.kind & CALLBACK_TYPEMASK) == CALLBACK_FUNCTION) call_wait();
	snd.cclose(&w->conv);
	mem_put(w);
	return MMSYSERR_NOERROR;
}
static MMRESULT prepare(HANDLE h, LPWAVEHDR p, UINT n, int dir)
{
	if (!get(h, dir)) return MMSYSERR_INVALHANDLE;
	if (!p || n < sizeof *p) return MMSYSERR_INVALPARAM;
	if (p->dwFlags & WHDR_INQUEUE) return WAVERR_STILLPLAYING;
	p->dwFlags |= WHDR_PREPARED;
	p->lpNext = NULL;
	p->reserved = 0;
	return MMSYSERR_NOERROR;
}
static MMRESULT unprepare(HANDLE h, LPWAVEHDR p, UINT n, int dir)
{
	if (!get(h, dir)) return MMSYSERR_INVALHANDLE;
	if (!p || n < sizeof *p) return MMSYSERR_INVALPARAM;
	if (p->dwFlags & WHDR_INQUEUE) return WAVERR_STILLPLAYING;
	p->dwFlags &= ~(DWORD)WHDR_PREPARED;
	return MMSYSERR_NOERROR;
}
static MMRESULT append(HANDLE h, LPWAVEHDR p, UINT n, int dir)
{
	struct wave *w = get(h, dir);
	if (!w) return MMSYSERR_INVALHANDLE;
	if (!p || n < sizeof *p || (!p->lpData && p->dwBufferLength)) return MMSYSERR_INVALPARAM;
	if (!(p->dwFlags & WHDR_PREPARED)) return WAVERR_UNPREPARED;
	if (p->dwFlags & WHDR_INQUEUE) return WAVERR_STILLPLAYING;
	snd.lock(dir, TRUE);
	p->dwFlags = (p->dwFlags & ~(DWORD)WHDR_DONE) | WHDR_INQUEUE;
	p->lpNext = NULL;
	p->reserved = 0;
	if (dir == DIN) p->dwBytesRecorded = 0;
	if (w->last) w->last->lpNext = p; else w->first = p;
	w->last = p;
	if (!w->cur) w->cur = p;
	BOOL on = w->run && !w->src.on;
	snd.lock(dir, FALSE);
	if (on) snd.start(dir, &w->src);
	return MMSYSERR_NOERROR;
}
static MMRESULT position(HANDLE h, LPMMTIME t, UINT n, int dir)
{
	struct wave *w = get(h, dir);
	int rate;
	if (!w) return MMSYSERR_INVALHANDLE;
	if (!t || n < sizeof *t) return MMSYSERR_INVALPARAM;
	snd.format(dir, &rate, NULL, NULL);
	snd.lock(dir, TRUE);
	double f = (double)w->frames;
	if (dir == DOUT) {
		double late = w->mark ? (double)w->mark - snd.heard(DOUT) : 0;
		if (late > 0) f -= late * w->rate / rate;
		if (f < w->heard) f = w->heard;
		w->heard = f;
	}
	snd.lock(dir, FALSE);
	UINT64 v = (UINT64)f;
	switch (t->wType) {
	case TIME_MS: t->u.ms = (DWORD)(v * 1000 / (UINT64)w->rate); break;
	case TIME_SAMPLES: t->u.sample = (DWORD)v; break;
	default: t->wType = TIME_BYTES; t->u.cb = (DWORD)(v * (UINT64)w->bytes); break;
	}
	return MMSYSERR_NOERROR;
}

static MMRESULT caps(UINT_PTR id, int dir, WCHAR *name, DWORD *formats, WORD *ch)
{
	if ((id != WAVE_MAPPER && id != (UINT_PTR)-1 && id >= devices(dir) && !get((HANDLE)id, dir)) || !devices(dir)) return MMSYSERR_BADDEVICEID;
	WCHAR n[200];
	if (id == WAVE_MAPPER || id == (UINT_PTR)-1) wcscpy(n, dir == DOUT ? L"Microsoft Sound Mapper" : L"Microsoft Sound Mapper"); else snd.name(dir, n, COUNT(n));
	wcs_copy(name, n, MAXPNAMELEN);
	*formats = 0x000fffff;
	*ch = 2;
	return MMSYSERR_NOERROR;
}

/* ---- waveOut ------------------------------------------------------------------------------------------------------------------------ */

EXPORT UINT WINAPI waveOutGetNumDevs(void) { return devices(DOUT); }
EXPORT MMRESULT WINAPI waveOutGetDevCapsW(UINT_PTR id, LPWAVEOUTCAPSW c, UINT n)
{
	WAVEOUTCAPSW t = { .wMid = 1, .wPid = 100, .vDriverVersion = 0xa00 };
	if (!c) return MMSYSERR_INVALPARAM;
	MMRESULT r = caps(id, DOUT, t.szPname, &t.dwFormats, &t.wChannels);
	t.dwSupport = WAVECAPS_VOLUME | WAVECAPS_LRVOLUME | WAVECAPS_SAMPLEACCURATE;
	if (!r) memcpy(c, &t, min(n, sizeof t));
	return r;
}
EXPORT MMRESULT WINAPI waveOutGetDevCapsA(UINT_PTR id, LPWAVEOUTCAPSA c, UINT n)
{
	WAVEOUTCAPSW w;
	WAVEOUTCAPSA t = { .wMid = 1, .wPid = 100, .vDriverVersion = 0xa00 };
	MMRESULT r = waveOutGetDevCapsW(id, &w, sizeof w);
	if (r || !c) return r ? r : MMSYSERR_INVALPARAM;
	WideCharToMultiByte(CP_ACP, 0, w.szPname, -1, t.szPname, MAXPNAMELEN, NULL, NULL);
	t.szPname[MAXPNAMELEN - 1] = 0;
	t.dwFormats = w.dwFormats; t.wChannels = w.wChannels; t.dwSupport = w.dwSupport;
	memcpy(c, &t, min(n, sizeof t));
	return r;
}
EXPORT MMRESULT WINAPI waveOutOpen(LPHWAVEOUT o, UINT id, LPCWAVEFORMATEX f, DWORD_PTR cb, DWORD_PTR inst, DWORD fl) { return open_wave((HANDLE *)o, id, f, cb, inst, fl, DOUT); }
EXPORT MMRESULT WINAPI waveOutClose(HWAVEOUT h) { return close_wave(h, DOUT); }
EXPORT MMRESULT WINAPI waveOutPrepareHeader(HWAVEOUT h, LPWAVEHDR p, UINT n) { return prepare(h, p, n, DOUT); }
EXPORT MMRESULT WINAPI waveOutUnprepareHeader(HWAVEOUT h, LPWAVEHDR p, UINT n) { return unprepare(h, p, n, DOUT); }
EXPORT MMRESULT WINAPI waveOutWrite(HWAVEOUT h, LPWAVEHDR p, UINT n) { return append(h, p, n, DOUT); }
EXPORT MMRESULT WINAPI waveOutPause(HWAVEOUT h) { struct wave *w = get(h, DOUT); if (!w) return MMSYSERR_INVALHANDLE; w->run = FALSE; snd.stop(DOUT, &w->src); return MMSYSERR_NOERROR; }
EXPORT MMRESULT WINAPI waveOutRestart(HWAVEOUT h) { struct wave *w = get(h, DOUT); if (!w) return MMSYSERR_INVALHANDLE; w->run = TRUE; if (w->first) snd.start(DOUT, &w->src); return MMSYSERR_NOERROR; }
EXPORT MMRESULT WINAPI waveOutReset(HWAVEOUT h) { struct wave *w = get(h, DOUT); if (!w) return MMSYSERR_INVALHANDLE; snd.stop(DOUT, &w->src); flush(w); w->run = TRUE; call_wait(); return MMSYSERR_NOERROR; }
EXPORT MMRESULT WINAPI waveOutBreakLoop(HWAVEOUT h) { struct wave *w = get(h, DOUT); if (!w) return MMSYSERR_INVALHANDLE; snd.lock(DOUT, TRUE); w->loops = 1; snd.lock(DOUT, FALSE); return MMSYSERR_NOERROR; }
EXPORT MMRESULT WINAPI waveOutGetPosition(HWAVEOUT h, LPMMTIME t, UINT n) { return position(h, t, n, DOUT); }
EXPORT MMRESULT WINAPI waveOutGetID(HWAVEOUT h, LPUINT id) { if (!get(h, DOUT)) return MMSYSERR_INVALHANDLE; if (!id) return MMSYSERR_INVALPARAM; *id = 0; return MMSYSERR_NOERROR; }
static DWORD all_volume = 0xffffffff;
static void volume(struct wave *w)
{
	float l = LOWORD(w->vol) / 65535.f * LOWORD(all_volume) / 65535.f, r = HIWORD(w->vol) / 65535.f * HIWORD(all_volume) / 65535.f;
	for (int i = 0; i < 8; i++) w->conv.gain[i] = w->conv.ch == 1 ? (l + r) / 2 : i & 1 ? r : l;
}
EXPORT MMRESULT WINAPI waveOutSetVolume(HWAVEOUT h, DWORD v) { struct wave *w = get(h, DOUT); if (w) { w->vol = v; volume(w); return MMSYSERR_NOERROR; } if ((UINT_PTR)h >= devices(DOUT) && (UINT)(UINT_PTR)h != WAVE_MAPPER) return MMSYSERR_INVALHANDLE; all_volume = v; return MMSYSERR_NOERROR; }
EXPORT MMRESULT WINAPI waveOutGetVolume(HWAVEOUT h, LPDWORD v) { struct wave *w = get(h, DOUT); if (!v) return MMSYSERR_INVALPARAM; if (!w && (UINT_PTR)h >= devices(DOUT) && (UINT)(UINT_PTR)h != WAVE_MAPPER) return MMSYSERR_INVALHANDLE; *v = w ? w->vol : all_volume; return MMSYSERR_NOERROR; }
EXPORT MMRESULT WINAPI waveOutGetPitch(HWAVEOUT h, LPDWORD v) { UNUSED(v); return get(h, DOUT) ? MMSYSERR_NOTSUPPORTED : MMSYSERR_INVALHANDLE; }
EXPORT MMRESULT WINAPI waveOutSetPitch(HWAVEOUT h, DWORD v) { UNUSED(v); return get(h, DOUT) ? MMSYSERR_NOTSUPPORTED : MMSYSERR_INVALHANDLE; }
EXPORT MMRESULT WINAPI waveOutGetPlaybackRate(HWAVEOUT h, LPDWORD v) { UNUSED(v); return get(h, DOUT) ? MMSYSERR_NOTSUPPORTED : MMSYSERR_INVALHANDLE; }
EXPORT MMRESULT WINAPI waveOutSetPlaybackRate(HWAVEOUT h, DWORD v) { UNUSED(v); return get(h, DOUT) ? MMSYSERR_NOTSUPPORTED : MMSYSERR_INVALHANDLE; }
EXPORT MMRESULT WINAPI waveOutGetErrorTextW(MMRESULT e, LPWSTR t, UINT n) { return error_text(e, t, n, 0); }
EXPORT MMRESULT WINAPI waveOutGetErrorTextA(MMRESULT e, LPSTR t, UINT n) { WCHAR w[MAXERRORLENGTH]; MMRESULT r = error_text(e, w, COUNT(w), 0); if (!r && t && n) { WideCharToMultiByte(CP_ACP, 0, w, -1, t, (int)n, NULL, NULL); t[n - 1] = 0; } return r; }
/* questions to the driver: the name of its device is the one that has an answer */
static MMRESULT message(UINT m, DWORD_PTR a, DWORD_PTR b, int dir)
{
	static const WCHAR *const id[2] = { L"{0.0.0.00000000}.{5f1b8d3a-6c44-4f0e-9a51-7261736f0001}", L"{0.0.1.00000000}.{5f1b8d3a-6c44-4f0e-9a51-7261736f0002}" };
	if (m == 0x800 + 17) { if (!a) return MMSYSERR_INVALPARAM; *(ULONG *)a = (ULONG)(wcslen(id[dir]) + 1) * 2; return MMSYSERR_NOERROR; }                      /* DRV_QUERYFUNCTIONINSTANCEIDSIZE */
	if (m == 0x800 + 18) { if (!a || b < (wcslen(id[dir]) + 1) * 2) return MMSYSERR_INVALPARAM; wcscpy((WCHAR *)a, id[dir]); return MMSYSERR_NOERROR; }       /* DRV_QUERYFUNCTIONINSTANCEID */
	if (m == 0x2000 + 0x15) { if (a) *(DWORD *)a = 0; if (b) *(DWORD *)b = 0; return MMSYSERR_NOERROR; }                                                        /* DRVM_MAPPER_PREFERRED_GET */
	return MMSYSERR_NOTSUPPORTED;
}
EXPORT MMRESULT WINAPI waveOutMessage(HWAVEOUT h, UINT m, DWORD_PTR a, DWORD_PTR b) { UNUSED(h); return message(m, a, b, DOUT); }

/* ---- waveIn -------------------------------------------------------------------------------------------------------------------------- */

EXPORT UINT WINAPI waveInGetNumDevs(void) { return devices(DIN); }
EXPORT MMRESULT WINAPI waveInGetDevCapsW(UINT_PTR id, LPWAVEINCAPSW c, UINT n) { WAVEINCAPSW t = { .wMid = 1, .wPid = 101, .vDriverVersion = 0xa00 }; if (!c) return MMSYSERR_INVALPARAM; MMRESULT r = caps(id, DIN, t.szPname, &t.dwFormats, &t.wChannels); if (!r) memcpy(c, &t, min(n, sizeof t)); return r; }
EXPORT MMRESULT WINAPI waveInGetDevCapsA(UINT_PTR id, LPWAVEINCAPSA c, UINT n)
{
	WAVEINCAPSW w;
	WAVEINCAPSA t = { .wMid = 1, .wPid = 101, .vDriverVersion = 0xa00 };
	MMRESULT r = waveInGetDevCapsW(id, &w, sizeof w);
	if (r || !c) return r ? r : MMSYSERR_INVALPARAM;
	WideCharToMultiByte(CP_ACP, 0, w.szPname, -1, t.szPname, MAXPNAMELEN, NULL, NULL);
	t.szPname[MAXPNAMELEN - 1] = 0;
	t.dwFormats = w.dwFormats; t.wChannels = w.wChannels;
	memcpy(c, &t, min(n, sizeof t));
	return r;
}
EXPORT MMRESULT WINAPI waveInOpen(LPHWAVEIN o, UINT id, LPCWAVEFORMATEX f, DWORD_PTR cb, DWORD_PTR inst, DWORD fl) { return open_wave((HANDLE *)o, id, f, cb, inst, fl, DIN); }
EXPORT MMRESULT WINAPI waveInClose(HWAVEIN h) { return close_wave(h, DIN); }
EXPORT MMRESULT WINAPI waveInPrepareHeader(HWAVEIN h, LPWAVEHDR p, UINT n) { return prepare(h, p, n, DIN); }
EXPORT MMRESULT WINAPI waveInUnprepareHeader(HWAVEIN h, LPWAVEHDR p, UINT n) { return unprepare(h, p, n, DIN); }
EXPORT MMRESULT WINAPI waveInAddBuffer(HWAVEIN h, LPWAVEHDR p, UINT n) { return append(h, p, n, DIN); }
EXPORT MMRESULT WINAPI waveInStart(HWAVEIN h) { struct wave *w = get(h, DIN); if (!w) return MMSYSERR_INVALHANDLE; w->run = TRUE; snd.start(DIN, &w->src); return MMSYSERR_NOERROR; }
EXPORT MMRESULT WINAPI waveInStop(HWAVEIN h)
{
	struct wave *w = get(h, DIN);
	if (!w) return MMSYSERR_INVALHANDLE;
	w->run = FALSE;
	snd.stop(DIN, &w->src);
	/* the one being filled comes back with what it has */
	snd.lock(DIN, TRUE);
	if (w->first && w->first->dwBytesRecorded) finish(w);
	snd.lock(DIN, FALSE);
	return MMSYSERR_NOERROR;
}
EXPORT MMRESULT WINAPI waveInReset(HWAVEIN h) { struct wave *w = get(h, DIN); if (!w) return MMSYSERR_INVALHANDLE; w->run = FALSE; snd.stop(DIN, &w->src); flush(w); call_wait(); return MMSYSERR_NOERROR; }
EXPORT MMRESULT WINAPI waveInGetPosition(HWAVEIN h, LPMMTIME t, UINT n) { return position(h, t, n, DIN); }
EXPORT MMRESULT WINAPI waveInGetID(HWAVEIN h, LPUINT id) { if (!get(h, DIN)) return MMSYSERR_INVALHANDLE; if (!id) return MMSYSERR_INVALPARAM; *id = 0; return MMSYSERR_NOERROR; }
EXPORT MMRESULT WINAPI waveInGetErrorTextW(MMRESULT e, LPWSTR t, UINT n) { return error_text(e, t, n, 0); }
EXPORT MMRESULT WINAPI waveInGetErrorTextA(MMRESULT e, LPSTR t, UINT n) { return waveOutGetErrorTextA(e, t, n); }
EXPORT MMRESULT WINAPI waveInMessage(HWAVEIN h, UINT m, DWORD_PTR a, DWORD_PTR b) { UNUSED(h); return message(m, a, b, DIN); }
