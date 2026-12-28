/* SPDX-License-Identifier: EUPL-1.2 */
/* midi.c: midiOut and midiStream play on the synthesizer of synth.c; there is no MIDI input */
#include "mm.h"
#include "synth.h"

struct midi {
	DWORD magic;
	SNDSRC src;
	struct synth s;
	struct call cb;
	DWORD vol;
	/* a stream: buffers of events with the time before each */
	BOOL stream, run;
	MIDIHDR *first, *last;
	DWORD at;                               /* bytes of the first that are done */
	BOOL waiting;                           /* the time before the next event has begun */
	double left, ticks, ms;                 /* ticks until the next event, ticks and ms since the start */
	DWORD div, tempo;
	int quiet;                              /* periods without a voice */
};
#define MAGIC 0x494d4f4du
#define M(s) ((struct midi *)((char *)(s) - offsetof(struct midi, src)))
static struct midi *get(HANDLE h) { struct midi *m = (struct midi *)h; return m && !((ULONG_PTR)h & 7) && (ULONG_PTR)h > 0xffff && m->magic == MAGIC ? m : NULL; }
static BOOL device(void) { return snd_ready() && snd.there(DOUT); }

static void finish(struct midi *m)
{
	MIDIHDR *h = m->first;
	m->first = h->lpNext;
	if (!m->first) m->last = NULL;
	m->at = 0;
	h->lpNext = NULL;
	h->dwFlags = (h->dwFlags & ~(DWORD)MHDR_INQUEUE) | MHDR_DONE;
	call_program(&m->cb, m, MOM_DONE, (DWORD_PTR)h, 0);
}
/* seconds of one tick */
static double tick(const struct midi *m)
{
	if (m->div & 0x8000) { int fps = -(signed char)(m->div >> 8), sub = m->div & 0xff; return fps > 0 && sub ? 1.0 / ((fps == 29 ? 29.97 : fps) * sub) : .001; }
	return m->div ? m->tempo / 1000000.0 / m->div : .001;
}
static void event(struct midi *m, MIDIHDR *h, const DWORD *e)
{
	DWORD v = e[2], n = v & 0xffffff;
	switch (v >> 24 & 0xbf) {
	case MEVT_SHORTMSG: synth_short(&m->s, v & 0xffffff); break;
	case MEVT_TEMPO: if (n) m->tempo = n; break;
	case MEVT_LONGMSG: synth_sysex(&m->s, (const BYTE *)(e + 3), (int)n); break;
	}
	if (v & MEVT_F_CALLBACK) { h->dwOffset = m->at; call_program(&m->cb, m, MOM_POSITIONCB, (DWORD_PTR)h, 0); }
}
static void period(SNDSRC *q, float *mix, int n, int ch, int rate)
{
	struct midi *m = M(q);
	int done = 0;
	while (done < n) {
		int step = n - done;
		if (m->stream && m->run) {
			double t = tick(m) * rate;      /* frames of a tick */
			while (m->first) {
				MIDIHDR *h = m->first;
				DWORD e[3];
				if (m->at + 12 > h->dwBytesRecorded) { finish(m); continue; }
				memcpy(e, h->lpData + m->at, 12);
				if (!m->waiting) { m->left += e[0]; m->waiting = TRUE; }
				if (m->left * t >= 1) { step = min(step, (int)(m->left * t)); break; }
				DWORD size = 12 + (e[2] & MEVT_F_LONG ? ((e[2] & 0xffffff) + 3) & ~3u : 0);
				if (m->at + size > h->dwBytesRecorded) { finish(m); m->waiting = FALSE; continue; }
				event(m, h, (const DWORD *)(h->lpData + m->at));
				t = tick(m) * rate;
				m->at += size;
				m->waiting = FALSE;
				if (m->at + 12 > h->dwBytesRecorded) finish(m);
			}
			double k = step / t;
			if (m->first) m->left -= k; else m->left = 0;
			m->ticks += k;
			m->ms += step * 1000.0 / rate;
		}
		synth_mix(&m->s, mix + done * ch, step, ch);
		done += step;
	}
}
static void start(struct midi *m) { if (!m->src.on) snd.start(DOUT, &m->src); }

/* ---- midiOut ------------------------------------------------------------------------------------------------------------------- */

EXPORT UINT WINAPI midiOutGetNumDevs(void) { return device() ? 1 : 0; }
EXPORT MMRESULT WINAPI midiOutGetDevCapsW(UINT_PTR id, LPMIDIOUTCAPSW c, UINT n)
{
	MIDIOUTCAPSW t = { .wMid = 1, .wPid = 102, .vDriverVersion = 0x100, .wTechnology = MOD_SWSYNTH, .wVoices = VOICES, .wNotes = VOICES, .wChannelMask = 0xffff, .dwSupport = MIDICAPS_VOLUME | MIDICAPS_LRVOLUME | MIDICAPS_STREAM };
	if (!c) return MMSYSERR_INVALPARAM;
	if (!device() || (id && (UINT)id != MIDI_MAPPER && !get((HANDLE)id))) return MMSYSERR_BADDEVICEID;
	wcscpy(t.szPname, (UINT)id == MIDI_MAPPER ? L"MIDI Mapper" : L"Ranix Synthesizer");
	memcpy(c, &t, min(n, sizeof t));
	return MMSYSERR_NOERROR;
}
EXPORT MMRESULT WINAPI midiOutGetDevCapsA(UINT_PTR id, LPMIDIOUTCAPSA c, UINT n)
{
	MIDIOUTCAPSW w;
	MMRESULT r = midiOutGetDevCapsW(id, &w, sizeof w);
	if (r || !c) return r ? r : MMSYSERR_INVALPARAM;
	MIDIOUTCAPSA t = { .wMid = w.wMid, .wPid = w.wPid, .vDriverVersion = w.vDriverVersion, .wTechnology = w.wTechnology, .wVoices = w.wVoices, .wNotes = w.wNotes, .wChannelMask = w.wChannelMask, .dwSupport = w.dwSupport };
	WideCharToMultiByte(CP_ACP, 0, w.szPname, -1, t.szPname, MAXPNAMELEN, NULL, NULL);
	memcpy(c, &t, min(n, sizeof t));
	return r;
}
static MMRESULT open_midi(HANDLE *o, UINT id, DWORD_PTR cb, DWORD_PTR inst, DWORD f, BOOL stream)
{
	int rate;
	if (!o) return MMSYSERR_INVALPARAM;
	*o = NULL;
	if (!device() || (id && id != MIDI_MAPPER)) return MMSYSERR_BADDEVICEID;
	if (!call_ok(cb, f)) return MMSYSERR_INVALFLAG;
	struct midi *m = mem_get(sizeof *m);
	if (!m) return MMSYSERR_NOMEM;
	snd.format(DOUT, &rate, NULL, NULL);
	m->magic = MAGIC;
	m->s.rate = rate;
	synth_reset(&m->s, TRUE);
	m->cb = (struct call){ f & CALLBACK_TYPEMASK, cb, inst };
	m->src.period = period;
	m->stream = stream;
	m->vol = 0xffffffff;
	m->div = 96;
	m->tempo = 500000;
	*o = m;
	call_program(&m->cb, m, MOM_OPEN, 0, 0);
	return MMSYSERR_NOERROR;
}
static MMRESULT close_midi(HANDLE h)
{
	struct midi *m = get(h);
	if (!m) return MMSYSERR_INVALHANDLE;
	if (m->first) return MIDIERR_STILLPLAYING;
	snd.stop(DOUT, &m->src);
	call_wait();
	m->magic = 0;
	call_program(&m->cb, m, MOM_CLOSE, 0, 0);
	if (m->cb.kind == CALLBACK_FUNCTION) call_wait();
	mem_put(m);
	return MMSYSERR_NOERROR;
}
EXPORT MMRESULT WINAPI midiOutOpen(LPHMIDIOUT o, UINT id, DWORD_PTR cb, DWORD_PTR inst, DWORD f) { return open_midi((HANDLE *)o, id, cb, inst, f, FALSE); }
EXPORT MMRESULT WINAPI midiOutClose(HMIDIOUT h) { return close_midi(h); }
EXPORT MMRESULT WINAPI midiOutShortMsg(HMIDIOUT h, DWORD v)
{
	struct midi *m = get(h);
	if (!m) return MMSYSERR_INVALHANDLE;
	start(m);
	snd.lock(DOUT, TRUE);
	synth_short(&m->s, v);
	snd.lock(DOUT, FALSE);
	return MMSYSERR_NOERROR;
}
EXPORT MMRESULT WINAPI midiOutPrepareHeader(HMIDIOUT h, LPMIDIHDR p, UINT n) { if (!get(h)) return MMSYSERR_INVALHANDLE; if (!p || n < offsetof(MIDIHDR, dwOffset) || !p->lpData) return MMSYSERR_INVALPARAM; if (p->dwFlags & MHDR_INQUEUE) return MIDIERR_STILLPLAYING; p->dwFlags = (p->dwFlags | MHDR_PREPARED) & ~(DWORD)MHDR_DONE; p->lpNext = NULL; return MMSYSERR_NOERROR; }
EXPORT MMRESULT WINAPI midiOutUnprepareHeader(HMIDIOUT h, LPMIDIHDR p, UINT n) { if (!get(h)) return MMSYSERR_INVALHANDLE; if (!p || n < offsetof(MIDIHDR, dwOffset)) return MMSYSERR_INVALPARAM; if (p->dwFlags & MHDR_INQUEUE) return MIDIERR_STILLPLAYING; p->dwFlags &= ~(DWORD)MHDR_PREPARED; return MMSYSERR_NOERROR; }
EXPORT MMRESULT WINAPI midiOutLongMsg(HMIDIOUT h, LPMIDIHDR p, UINT n)
{
	struct midi *m = get(h);
	if (!m) return MMSYSERR_INVALHANDLE;
	if (!p || n < offsetof(MIDIHDR, dwOffset)) return MMSYSERR_INVALPARAM;
	if (!(p->dwFlags & MHDR_PREPARED)) return MIDIERR_UNPREPARED;
	snd.lock(DOUT, TRUE);
	synth_sysex(&m->s, (const BYTE *)p->lpData, (int)p->dwBufferLength);
	snd.lock(DOUT, FALSE);
	p->dwFlags |= MHDR_DONE;
	call_program(&m->cb, m, MOM_DONE, (DWORD_PTR)p, 0);
	return MMSYSERR_NOERROR;
}
static void silence(struct midi *m) { for (int i = 0; i < 16; i++) { synth_short(&m->s, 0x78b0u | (DWORD)i); synth_short(&m->s, 0x79b0u | (DWORD)i); } }
EXPORT MMRESULT WINAPI midiOutReset(HMIDIOUT h)
{
	struct midi *m = get(h);
	if (!m) return MMSYSERR_INVALHANDLE;
	snd.lock(DOUT, TRUE);
	silence(m);
	while (m->first) finish(m);
	m->waiting = FALSE;
	m->left = 0;
	snd.lock(DOUT, FALSE);
	call_wait();
	return MMSYSERR_NOERROR;
}
static DWORD volume = 0xffffffff;
EXPORT MMRESULT WINAPI midiOutSetVolume(HMIDIOUT h, DWORD v)
{
	struct midi *m = get(h);
	if (!m && (UINT_PTR)h && (UINT)(UINT_PTR)h != MIDI_MAPPER) return MMSYSERR_INVALHANDLE;
	if (m) { m->vol = v; float f = (LOWORD(v) + HIWORD(v)) / 131070.f; snd.lock(DOUT, TRUE); m->s.master = f; snd.lock(DOUT, FALSE); } else volume = v;
	return MMSYSERR_NOERROR;
}
EXPORT MMRESULT WINAPI midiOutGetVolume(HMIDIOUT h, LPDWORD v) { struct midi *m = get(h); if (!v) return MMSYSERR_INVALPARAM; if (!m && (UINT_PTR)h && (UINT)(UINT_PTR)h != MIDI_MAPPER) return MMSYSERR_INVALHANDLE; *v = m ? m->vol : volume; return MMSYSERR_NOERROR; }
EXPORT MMRESULT WINAPI midiOutGetID(HMIDIOUT h, LPUINT id) { if (!get(h)) return MMSYSERR_INVALHANDLE; if (!id) return MMSYSERR_INVALPARAM; *id = 0; return MMSYSERR_NOERROR; }
EXPORT MMRESULT WINAPI midiOutCachePatches(HMIDIOUT h, UINT b, LPWORD p, UINT f) { UNUSED(b); UNUSED(p); UNUSED(f); return get(h) ? MMSYSERR_NOERROR : MMSYSERR_INVALHANDLE; }
EXPORT MMRESULT WINAPI midiOutCacheDrumPatches(HMIDIOUT h, UINT b, LPWORD p, UINT f) { UNUSED(b); UNUSED(p); UNUSED(f); return get(h) ? MMSYSERR_NOERROR : MMSYSERR_INVALHANDLE; }
EXPORT MMRESULT WINAPI midiOutMessage(HMIDIOUT h, UINT m, DWORD_PTR a, DWORD_PTR b) { UNUSED(h); UNUSED(m); UNUSED(a); UNUSED(b); return MMSYSERR_NOTSUPPORTED; }
EXPORT MMRESULT WINAPI midiOutGetErrorTextW(MMRESULT e, LPWSTR t, UINT n) { return error_text(e, t, n, 1); }
EXPORT MMRESULT WINAPI midiOutGetErrorTextA(MMRESULT e, LPSTR t, UINT n) { WCHAR w[MAXERRORLENGTH]; MMRESULT r = error_text(e, w, COUNT(w), 1); if (!r && t && n) { WideCharToMultiByte(CP_ACP, 0, w, -1, t, (int)n, NULL, NULL); t[n - 1] = 0; } return r; }
EXPORT MMRESULT WINAPI midiConnect(HMIDI h, HMIDIOUT o, LPVOID r) { UNUSED(h); UNUSED(o); UNUSED(r); return MMSYSERR_INVALHANDLE; }
EXPORT MMRESULT WINAPI midiDisconnect(HMIDI h, HMIDIOUT o, LPVOID r) { UNUSED(h); UNUSED(o); UNUSED(r); return MMSYSERR_INVALHANDLE; }

/* ---- midiStream ------------------------------------------------------------------------------------------------------------------ */

EXPORT MMRESULT WINAPI midiStreamOpen(LPHMIDISTRM o, LPUINT id, DWORD n, DWORD_PTR cb, DWORD_PTR inst, DWORD f) { if (!id || n != 1) return MMSYSERR_INVALPARAM; return open_midi((HANDLE *)o, *id, cb, inst, f, TRUE); }
EXPORT MMRESULT WINAPI midiStreamClose(HMIDISTRM h) { struct midi *m = get(h); if (!m) return MMSYSERR_INVALHANDLE; midiOutReset((HMIDIOUT)h); return close_midi(h); }
EXPORT MMRESULT WINAPI midiStreamOut(HMIDISTRM h, LPMIDIHDR p, UINT n)
{
	struct midi *m = get(h);
	if (!m || !m->stream) return MMSYSERR_INVALHANDLE;
	if (!p || n < sizeof *p || p->dwBytesRecorded > p->dwBufferLength || p->dwBytesRecorded & 3) return MMSYSERR_INVALPARAM;
	if (!(p->dwFlags & MHDR_PREPARED)) return MIDIERR_UNPREPARED;
	if (p->dwFlags & MHDR_INQUEUE) return MIDIERR_STILLPLAYING;
	snd.lock(DOUT, TRUE);
	p->dwFlags = (p->dwFlags & ~(DWORD)MHDR_DONE) | MHDR_INQUEUE | MHDR_ISSTRM;
	p->lpNext = NULL;
	if (m->last) m->last->lpNext = p; else { m->first = p; m->at = 0; }
	m->last = p;
	snd.lock(DOUT, FALSE);
	return MMSYSERR_NOERROR;
}
EXPORT MMRESULT WINAPI midiStreamRestart(HMIDISTRM h) { struct midi *m = get(h); if (!m || !m->stream) return MMSYSERR_INVALHANDLE; m->run = TRUE; start(m); return MMSYSERR_NOERROR; }
EXPORT MMRESULT WINAPI midiStreamPause(HMIDISTRM h) { struct midi *m = get(h); if (!m || !m->stream) return MMSYSERR_INVALHANDLE; snd.lock(DOUT, TRUE); m->run = FALSE; for (int i = 0; i < 16; i++) synth_short(&m->s, 0x7bb0u | (DWORD)i); snd.lock(DOUT, FALSE); return MMSYSERR_NOERROR; }
EXPORT MMRESULT WINAPI midiStreamStop(HMIDISTRM h) { struct midi *m = get(h); if (!m || !m->stream) return MMSYSERR_INVALHANDLE; m->run = FALSE; midiOutReset((HMIDIOUT)h); m->ticks = m->ms = 0; return MMSYSERR_NOERROR; }
EXPORT MMRESULT WINAPI midiStreamPosition(HMIDISTRM h, LPMMTIME t, UINT n)
{
	struct midi *m = get(h);
	if (!m || !m->stream) return MMSYSERR_INVALHANDLE;
	if (!t || n < sizeof *t) return MMSYSERR_INVALPARAM;
	snd.lock(DOUT, TRUE);
	if (t->wType == TIME_TICKS) t->u.ticks = (DWORD)m->ticks; else { t->wType = TIME_MS; t->u.ms = (DWORD)m->ms; }
	snd.lock(DOUT, FALSE);
	return MMSYSERR_NOERROR;
}
EXPORT MMRESULT WINAPI midiStreamProperty(HMIDISTRM h, LPBYTE p, DWORD f)
{
	struct midi *m = get(h);
	if (!m || !m->stream) return MMSYSERR_INVALHANDLE;
	DWORD *v = (DWORD *)p;                  /* size, value: MIDIPROPTIMEDIV and MIDIPROPTEMPO alike */
	if (!v || v[0] < 8) return MMSYSERR_INVALPARAM;
	DWORD *x = f & MIDIPROP_TIMEDIV ? &m->div : f & MIDIPROP_TEMPO ? &m->tempo : NULL;
	if (!x || !(f & (MIDIPROP_SET | MIDIPROP_GET))) return MMSYSERR_INVALPARAM;
	snd.lock(DOUT, TRUE);
	if (f & MIDIPROP_SET) *x = v[1]; else v[1] = *x;
	snd.lock(DOUT, FALSE);
	return MMSYSERR_NOERROR;
}

/* ---- midiIn: no keyboards ------------------------------------------------------------------------------------------------------------- */

EXPORT UINT WINAPI midiInGetNumDevs(void) { return 0; }
EXPORT MMRESULT WINAPI midiInGetDevCapsW(UINT_PTR d, LPMIDIINCAPSW c, UINT n) { UNUSED(d); UNUSED(c); UNUSED(n); return MMSYSERR_BADDEVICEID; }
EXPORT MMRESULT WINAPI midiInGetDevCapsA(UINT_PTR d, LPMIDIINCAPSA c, UINT n) { UNUSED(d); UNUSED(c); UNUSED(n); return MMSYSERR_BADDEVICEID; }
EXPORT MMRESULT WINAPI midiInOpen(LPHMIDIIN o, UINT d, DWORD_PTR cb, DWORD_PTR i, DWORD f) { UNUSED(d); UNUSED(cb); UNUSED(i); UNUSED(f); if (o) *o = NULL; return MMSYSERR_BADDEVICEID; }
EXPORT MMRESULT WINAPI midiInClose(HMIDIIN h) { UNUSED(h); return MMSYSERR_INVALHANDLE; }
EXPORT MMRESULT WINAPI midiInPrepareHeader(HMIDIIN h, LPMIDIHDR p, UINT n) { UNUSED(h); UNUSED(p); UNUSED(n); return MMSYSERR_INVALHANDLE; }
EXPORT MMRESULT WINAPI midiInUnprepareHeader(HMIDIIN h, LPMIDIHDR p, UINT n) { UNUSED(h); UNUSED(p); UNUSED(n); return MMSYSERR_INVALHANDLE; }
EXPORT MMRESULT WINAPI midiInAddBuffer(HMIDIIN h, LPMIDIHDR p, UINT n) { UNUSED(h); UNUSED(p); UNUSED(n); return MMSYSERR_INVALHANDLE; }
EXPORT MMRESULT WINAPI midiInStart(HMIDIIN h) { UNUSED(h); return MMSYSERR_INVALHANDLE; }
EXPORT MMRESULT WINAPI midiInStop(HMIDIIN h) { UNUSED(h); return MMSYSERR_INVALHANDLE; }
EXPORT MMRESULT WINAPI midiInReset(HMIDIIN h) { UNUSED(h); return MMSYSERR_INVALHANDLE; }
EXPORT MMRESULT WINAPI midiInGetID(HMIDIIN h, LPUINT d) { UNUSED(h); UNUSED(d); return MMSYSERR_INVALHANDLE; }
EXPORT MMRESULT WINAPI midiInMessage(HMIDIIN h, UINT m, DWORD_PTR a, DWORD_PTR b) { UNUSED(h); UNUSED(m); UNUSED(a); UNUSED(b); return MMSYSERR_NOTSUPPORTED; }
EXPORT MMRESULT WINAPI midiInGetErrorTextW(MMRESULT e, LPWSTR t, UINT n) { return error_text(e, t, n, 1); }
EXPORT MMRESULT WINAPI midiInGetErrorTextA(MMRESULT e, LPSTR t, UINT n) { return midiOutGetErrorTextA(e, t, n); }
