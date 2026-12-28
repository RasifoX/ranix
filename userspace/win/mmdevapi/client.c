/* SPDX-License-Identifier: EUPL-1.2 */
/* client.c: one stream of sound, as WASAPI has it: IAudioClient and its services */
#include "audio.h"

struct client {
	IAudioClient3 c;
	IAudioRenderClient r;
	IAudioCaptureClient k;
	IAudioClock clk;
	IAudioClock2 clk2;
	IAudioStreamVolume sv;
	LONG refs;
	struct client *next;
	int dir;
	BOOL ready, running, loop;
	DWORD flags;
	struct session *ses;
	SNDSRC src;
	SNDCONV conv;
	WAVEFORMATEX *fmt;
	int bytes;                              /* of a frame */
	HANDLE event;
	BYTE *ring, *flat;                      /* flat: a piece that would cross the end */
	UINT32 cap;
	UINT64 rd, wr;                          /* frames taken and given since the start */
	LONG64 mark;                            /* the engine's frame when rd was heard */
	double heard;                           /* never goes back */
	UINT32 out;                             /* frames handed to the program: GetBuffer without ReleaseBuffer */
	BOOL pending, flat_used, gap;
	float vol[8];
	UINT64 when;                            /* 100 ns, when the oldest frame of the ring was recorded */
};
static struct client *all;
static CRITICAL_SECTION list_lock = { .DebugInfo = (void *)-1, .LockCount = -1 };

#define OF(t, field) ((struct client *)((char *)(t) - offsetof(struct client, field)))
#define DEV(c) ((c)->loop ? RXSND_OUT : (c)->dir)
#define NEED(c) if (!(c)->ready) return AUDCLNT_E_NOT_INITIALIZED
static UINT64 stamp(void) { LARGE_INTEGER q, f; QueryPerformanceCounter(&q); QueryPerformanceFrequency(&f); return (UINT64)(q.QuadPart / f.QuadPart * 10000000 + q.QuadPart % f.QuadPart * 10000000 / f.QuadPart); }

/* ---- in the sound thread ------------------------------------------------------------------------------------------------- */

static void play(SNDSRC *s, float *mix, int n, int ch, int rate)
{
	struct client *c = OF(s, src);
	int done = 0;
	UINT64 was = c->rd;
	UNUSED(rate);
	for (int i = 0; i < 3 && done < n; i++) {
		int need = SndRtxConvNeed(&c->conv, n - done);
		UINT32 at = (UINT32)(c->rd % c->cap), k = (UINT32)min((UINT64)need, c->wr - c->rd);
		k = min(k, c->cap - at);
		if (!k && need) break;
		done += SndRtxConvMix(&c->conv, c->ring + (SIZE_T)at * (SIZE_T)c->bytes, (int)k, mix + done * ch, n - done);
		c->rd += k;
	}
	if (c->rd != was) c->mark = SndRtxMixed(RXSND_OUT) - n + done;
	if (c->event) SetEvent(c->event);
}
static void record(SNDSRC *s, float *p, int n, int ch, int rate)
{
	struct client *c = OF(s, src);
	int most = (int)((LONG64)n * c->conv.rate / rate) + 2;
	/* nobody fetches: the oldest goes */
	if (c->wr - c->rd + (UINT32)most > c->cap && !c->pending) { UINT64 d = c->wr - c->rd + (UINT32)most - c->cap; c->rd += d; c->gap = TRUE; }
	UINT32 at = (UINT32)(c->wr % c->cap), room = c->cap - (UINT32)(c->wr - c->rd), k = min(room, c->cap - at);
	if (k < (UINT32)most) {
		/* over the end of the ring: by way of a small buffer */
		BYTE t[4096];
		int step = min(most, (int)(sizeof t / (UINT32)c->bytes));
		for (int in = 0; ; in = 1) {
			int g = SndRtxConvTake(&c->conv, p, in ? 0 : n, t, step);
			for (int i = 0; i < g; i++) if (c->wr - c->rd < c->cap) { memcpy(c->ring + (SIZE_T)(c->wr % c->cap) * (SIZE_T)c->bytes, t + i * c->bytes, (SIZE_T)c->bytes); c->wr++; } else c->gap = TRUE;
			if (g < step) break;
		}
	} else c->wr += (UINT32)SndRtxConvTake(&c->conv, p, n, c->ring + (SIZE_T)at * (SIZE_T)c->bytes, (int)k);
	c->when = stamp();
	UNUSED(ch);
	if (c->event) SetEvent(c->event);
}

/* ---- IAudioClient3 ---------------------------------------------------------------------------------------------------------- */

static void gains(struct client *c) { for (int i = 0; i < 8; i++) c->conv.gain[i] = c->vol[i] * session_gain(c->ses, i); }
void clients_volume(struct session *s) { EnterCriticalSection(&list_lock); for (struct client *c = all; c; c = c->next) if (c->ses == s && c->ready) gains(c); LeaveCriticalSection(&list_lock); }
int session_streams(const struct session *s, BOOL run) { int n = 0; EnterCriticalSection(&list_lock); for (struct client *c = all; c; c = c->next) if (c->ses == s && c->ready && (!run || c->running)) n++; LeaveCriticalSection(&list_lock); return n; }

static HRESULT WINAPI cl_query(IAudioClient3 *t, REFIID i, void **o)
{
	if (!o) return E_POINTER;
	*o = NULL;
	return SAME(i, &IID_IUnknown) || SAME(i, &IID_IAudioClient) || SAME(i, &IID_IAudioClient2) || SAME(i, &IID_IAudioClient3) ? got(o, t) : E_NOINTERFACE;
}
static ULONG WINAPI cl_add(IAudioClient3 *t) { return (ULONG)InterlockedIncrement(&OF(t, c)->refs); }
static ULONG WINAPI cl_release(IAudioClient3 *t)
{
	struct client *c = OF(t, c);
	LONG n = InterlockedDecrement(&c->refs);
	if (n) return (ULONG)n;
	if (c->ready) SndRtxStop(DEV(c), &c->src);
	EnterCriticalSection(&list_lock);
	for (struct client **p = &all; *p; p = &(*p)->next) if (*p == c) { *p = c->next; break; }
	LeaveCriticalSection(&list_lock);
	SndRtxConvClose(&c->conv);
	mem_put(c->fmt);
	mem_put(c->ring);
	mem_put(c->flat);
	mem_put(c);
	return 0;
}
void mix_format(int dir, WAVEFORMATEXTENSIBLE *x)
{
	int rate, ch;
	static const GUID fl = { 3, 0, 0x10, { 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71 } };
	SndRtxFormat(dir, &rate, &ch, NULL);
	memset(x, 0, sizeof *x);
	x->Format = (WAVEFORMATEX){ WAVE_FORMAT_EXTENSIBLE, (WORD)ch, (DWORD)rate, (DWORD)(rate * ch * 4), (WORD)(ch * 4), 32, 22 };
	x->Samples.wValidBitsPerSample = 32;
	x->dwChannelMask = ch == 1 ? KSAUDIO_SPEAKER_MONO : ch == 2 ? KSAUDIO_SPEAKER_STEREO : 0;
	x->SubFormat = fl;
}
static HRESULT format_out(int dir, WAVEFORMATEX **o)
{
	WAVEFORMATEXTENSIBLE x;
	if (!o) return E_POINTER;
	*o = CoTaskMemAlloc(sizeof x);
	if (!*o) return E_OUTOFMEMORY;
	mix_format(dir, &x);
	memcpy(*o, &x, sizeof x);
	return S_OK;
}
static HRESULT format_ok(const struct client *c, const WAVEFORMATEX *f, BOOL convert)
{
	SNDCONV t;
	int rate, ch;
	SndRtxFormat(c->dir, &rate, &ch, NULL);
	if (!SndRtxConvOpen(&t, f, c->dir)) return AUDCLNT_E_UNSUPPORTED_FORMAT;
	SndRtxConvClose(&t);
	return convert || (t.rate == rate && t.ch == ch) ? S_OK : S_FALSE;
}
static HRESULT WINAPI cl_init(IAudioClient3 *t, AUDCLNT_SHAREMODE m, DWORD fl, REFERENCE_TIME dur, REFERENCE_TIME per, const WAVEFORMATEX *f, LPCGUID g)
{
	struct client *c = OF(t, c);
	int rate, period;
	if (!f) return E_POINTER;
	if (c->ready) return AUDCLNT_E_ALREADY_INITIALIZED;
	if (m == AUDCLNT_SHAREMODE_EXCLUSIVE) return AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED;
	if (m != AUDCLNT_SHAREMODE_SHARED) return E_INVALIDARG;
	if (fl & ~(DWORD)(AUDCLNT_STREAMFLAGS_CROSSPROCESS | AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_NOPERSIST | AUDCLNT_STREAMFLAGS_RATEADJUST | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | 0x70000000)) return AUDCLNT_E_INVALID_STREAM_FLAG;
	if (dur < 0 || per < 0) return E_INVALIDARG;
	if (fl & AUDCLNT_STREAMFLAGS_LOOPBACK && c->dir != RXSND_OUT) return AUDCLNT_E_WRONG_ENDPOINT_TYPE;
	if (format_ok(c, f, (fl & AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM) != 0) != S_OK) return AUDCLNT_E_UNSUPPORTED_FORMAT;
	c->loop = (fl & AUDCLNT_STREAMFLAGS_LOOPBACK) != 0;
	SIZE_T fs = sizeof *f + (f->wFormatTag == WAVE_FORMAT_PCM ? 0 : f->cbSize);
	c->fmt = mem_get(sizeof *f + f->cbSize);
	if (!c->fmt || !SndRtxConvOpen(&c->conv, f, c->loop ? RXSND_IN : c->dir)) return E_OUTOFMEMORY;
	memcpy(c->fmt, f, fs);
	if (f->wFormatTag == WAVE_FORMAT_PCM) c->fmt->cbSize = 0;
	SndRtxFormat(DEV(c), &rate, NULL, &period);
	c->bytes = c->conv.bytes;
	/* what is asked for, at least two periods and a bit, at most two seconds */
	UINT64 want = (UINT64)min(dur, 20000000) * (UINT64)c->conv.rate / 10000000, least = (UINT64)(period * 22 / 10) * (UINT64)c->conv.rate / (UINT64)rate;
	c->cap = (UINT32)max(want, least);
	c->ring = mem_get((SIZE_T)c->cap * (SIZE_T)c->bytes);
	c->flat = mem_get((SIZE_T)c->cap * (SIZE_T)c->bytes);
	if (!c->ring || !c->flat) return E_OUTOFMEMORY;
	c->src.period = c->dir == RXSND_OUT && !c->loop ? play : record;
	c->src.late = c->loop;
	c->flags = fl;
	c->ses = session_of(c->dir, g);
	c->ready = TRUE;
	gains(c);
	return S_OK;
}
static HRESULT WINAPI cl_size(IAudioClient3 *t, UINT32 *n) { struct client *c = OF(t, c); if (!n) return E_POINTER; *n = 0; NEED(c); *n = c->cap; return S_OK; }
static HRESULT WINAPI cl_latency(IAudioClient3 *t, REFERENCE_TIME *n) { struct client *c = OF(t, c); int r, p; if (!n) return E_POINTER; *n = 0; NEED(c); SndRtxFormat(DEV(c), &r, NULL, &p); *n = (REFERENCE_TIME)p * 10000000 / r; return S_OK; }
static HRESULT WINAPI cl_padding(IAudioClient3 *t, UINT32 *n)
{
	struct client *c = OF(t, c);
	if (!n) return E_POINTER;
	*n = 0;
	NEED(c);
	SndRtxLock(DEV(c), TRUE);
	*n = (UINT32)(c->wr - c->rd);
	SndRtxLock(DEV(c), FALSE);
	return S_OK;
}
static HRESULT WINAPI cl_supported(IAudioClient3 *t, AUDCLNT_SHAREMODE m, const WAVEFORMATEX *f, WAVEFORMATEX **o)
{
	struct client *c = OF(t, c);
	if (!f || (m == AUDCLNT_SHAREMODE_SHARED && !o)) return E_POINTER;
	if (o) *o = NULL;
	if (m == AUDCLNT_SHAREMODE_EXCLUSIVE) return AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED;
	if (m != AUDCLNT_SHAREMODE_SHARED) return E_INVALIDARG;
	if (format_ok(c, f, FALSE) == S_OK) return S_OK;
	HRESULT r = format_out(c->dir, o);
	return FAILED(r) ? r : S_FALSE;
}
static HRESULT WINAPI cl_mix(IAudioClient3 *t, WAVEFORMATEX **o) { return format_out(OF(t, c)->dir, o); }
static HRESULT WINAPI cl_periods(IAudioClient3 *t, REFERENCE_TIME *d, REFERENCE_TIME *m)
{
	int r, p;
	if (!d && !m) return E_POINTER;
	SndRtxFormat(OF(t, c)->dir, &r, NULL, &p);
	if (d) *d = (REFERENCE_TIME)p * 10000000 / r;
	if (m) *m = (REFERENCE_TIME)p * 10000000 / r;
	return S_OK;
}
static HRESULT WINAPI cl_start(IAudioClient3 *t)
{
	struct client *c = OF(t, c);
	NEED(c);
	if (c->running) return AUDCLNT_E_NOT_STOPPED;
	if (c->flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK && !c->event) return AUDCLNT_E_EVENTHANDLE_NOT_SET;
	c->running = TRUE;
	/* a loopback stream needs somebody to run the speakers: the engine does it with silence */
	if (!SndRtxStart(DEV(c), &c->src)) { c->running = FALSE; return AUDCLNT_E_ENDPOINT_CREATE_FAILED; }
	return S_OK;
}
static double heard(struct client *c)
{
	if (c->dir != RXSND_OUT || c->loop) return (double)c->wr;
	int rate;
	SndRtxFormat(RXSND_OUT, &rate, NULL, NULL);
	double late = (double)c->mark - SndRtxHeard(RXSND_OUT), h = (double)c->rd - (late > 0 && c->mark ? late * c->conv.rate / rate : 0);
	if (h > c->heard) c->heard = h;
	return c->heard;
}
static HRESULT WINAPI cl_stop(IAudioClient3 *t)
{
	struct client *c = OF(t, c);
	NEED(c);
	if (!c->running) return S_FALSE;
	SndRtxStop(DEV(c), &c->src);
	c->running = FALSE;
	return S_OK;
}
static HRESULT WINAPI cl_reset(IAudioClient3 *t)
{
	struct client *c = OF(t, c);
	NEED(c);
	if (c->running) return AUDCLNT_E_NOT_STOPPED;
	if (c->pending) return AUDCLNT_E_BUFFER_OPERATION_PENDING;
	SndRtxLock(DEV(c), TRUE);
	c->rd = c->wr = 0;
	c->mark = 0;
	c->heard = 0;
	SndRtxConvReset(&c->conv);
	SndRtxLock(DEV(c), FALSE);
	return S_OK;
}
static HRESULT WINAPI cl_event(IAudioClient3 *t, HANDLE h)
{
	struct client *c = OF(t, c);
	if (!h) return E_INVALIDARG;
	NEED(c);
	if (!(c->flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK)) return AUDCLNT_E_EVENTHANDLE_NOT_EXPECTED;
	SndRtxLock(DEV(c), TRUE);
	c->event = h;
	SndRtxLock(DEV(c), FALSE);
	return S_OK;
}
static HRESULT WINAPI cl_service(IAudioClient3 *t, REFIID i, void **o)
{
	struct client *c = OF(t, c);
	if (!o) return E_POINTER;
	*o = NULL;
	NEED(c);
	BOOL in = c->dir == RXSND_IN || c->loop;
	if (SAME(i, &IID_IAudioRenderClient)) return in ? AUDCLNT_E_WRONG_ENDPOINT_TYPE : got(o, &c->r);
	if (SAME(i, &IID_IAudioCaptureClient)) return in ? got(o, &c->k) : AUDCLNT_E_WRONG_ENDPOINT_TYPE;
	if (SAME(i, &IID_IAudioClock)) return got(o, &c->clk);
	if (SAME(i, &IID_IAudioClock2)) return got(o, &c->clk2);
	if (SAME(i, &IID_IAudioStreamVolume)) return got(o, &c->sv);
	return session_get(c->ses, i, o);
}
static HRESULT WINAPI cl_offload(IAudioClient3 *t, AUDIO_STREAM_CATEGORY a, WINBOOL *o) { UNUSED(t); UNUSED(a); if (!o) return E_POINTER; *o = FALSE; return S_OK; }
static HRESULT WINAPI cl_props(IAudioClient3 *t, const AudioClientProperties *p) { if (!p) return E_POINTER; return OF(t, c)->ready ? AUDCLNT_E_ALREADY_INITIALIZED : S_OK; }
static HRESULT WINAPI cl_limits(IAudioClient3 *t, const WAVEFORMATEX *f, WINBOOL e, REFERENCE_TIME *a, REFERENCE_TIME *b) { UNUSED(t); UNUSED(f); UNUSED(e); if (!a || !b) return E_POINTER; *a = 220000; *b = 20000000; return AUDCLNT_E_OFFLOAD_MODE_ONLY; }
static HRESULT WINAPI cl_engine(IAudioClient3 *t, const WAVEFORMATEX *f, UINT32 *d, UINT32 *u, UINT32 *a, UINT32 *b) { int p; if (!f || !d || !u || !a || !b) return E_POINTER; if (format_ok(OF(t, c), f, FALSE) != S_OK) return AUDCLNT_E_UNSUPPORTED_FORMAT; SndRtxFormat(OF(t, c)->dir, NULL, NULL, &p); *d = *u = *a = *b = (UINT32)p; return S_OK; }
static HRESULT WINAPI cl_current(IAudioClient3 *t, WAVEFORMATEX **f, UINT32 *n) { int p; if (!f || !n) return E_POINTER; SndRtxFormat(OF(t, c)->dir, NULL, NULL, &p); *n = (UINT32)p; return format_out(OF(t, c)->dir, f); }
static HRESULT WINAPI cl_init3(IAudioClient3 *t, DWORD fl, UINT32 n, const WAVEFORMATEX *f, LPCGUID g) { int p; if (!f) return E_POINTER; SndRtxFormat(OF(t, c)->dir, NULL, NULL, &p); if (n != (UINT32)p) return AUDCLNT_E_INVALID_DEVICE_PERIOD; return cl_init(t, AUDCLNT_SHAREMODE_SHARED, fl, 0, 0, f, g); }
static const IAudioClient3Vtbl cl_table = { cl_query, cl_add, cl_release, cl_init, cl_size, cl_latency, cl_padding, cl_supported, cl_mix, cl_periods, cl_start, cl_stop, cl_reset, cl_event, cl_service, cl_offload, cl_props, cl_limits, cl_engine, cl_current, cl_init3 };

/* ---- IAudioRenderClient ---------------------------------------------------------------------------------------------------- */

#define SHARED(pre, T, field, IID) \
	static HRESULT WINAPI pre##_query(T *t, REFIID i, void **o) { if (!o) return E_POINTER; *o = NULL; return SAME(i, &IID_IUnknown) || SAME(i, &IID) ? got(o, t) : E_NOINTERFACE; } \
	static ULONG WINAPI pre##_add(T *t) { return cl_add(&OF(t, field)->c); } \
	static ULONG WINAPI pre##_release(T *t) { return cl_release(&OF(t, field)->c); }
SHARED(re, IAudioRenderClient, r, IID_IAudioRenderClient)
static HRESULT WINAPI re_get(IAudioRenderClient *t, UINT32 n, BYTE **o)
{
	struct client *c = OF(t, r);
	if (!o) return E_POINTER;
	*o = NULL;
	if (c->pending) return AUDCLNT_E_OUT_OF_ORDER;
	if (!n) return S_OK;
	SndRtxLock(RXSND_OUT, TRUE);
	UINT32 used = (UINT32)(c->wr - c->rd);
	SndRtxLock(RXSND_OUT, FALSE);
	if (n > c->cap - used) return AUDCLNT_E_BUFFER_TOO_LARGE;
	UINT32 at = (UINT32)(c->wr % c->cap);
	c->flat_used = at + n > c->cap;
	*o = c->flat_used ? c->flat : c->ring + (SIZE_T)at * (SIZE_T)c->bytes;
	c->out = n;
	c->pending = TRUE;
	return S_OK;
}
static void silence(const struct client *c, BYTE *p, SIZE_T n) { memset(p, c->conv.kind == SND_U8 ? 0x80 : c->conv.kind == SND_ALAW ? 0xd5 : c->conv.kind == SND_MULAW ? 0xff : 0, n * (SIZE_T)c->bytes); }
static HRESULT WINAPI re_put(IAudioRenderClient *t, UINT32 n, DWORD fl)
{
	struct client *c = OF(t, r);
	if (!c->pending) return n ? AUDCLNT_E_OUT_OF_ORDER : S_OK;
	if (n > c->out) return AUDCLNT_E_INVALID_SIZE;
	UINT32 at = (UINT32)(c->wr % c->cap), a = min(n, c->cap - at);
	if (fl & AUDCLNT_BUFFERFLAGS_SILENT) { silence(c, c->ring + (SIZE_T)at * (SIZE_T)c->bytes, a); silence(c, c->ring, n - a); }
	else if (c->flat_used) { memcpy(c->ring + (SIZE_T)at * (SIZE_T)c->bytes, c->flat, (SIZE_T)a * (SIZE_T)c->bytes); memcpy(c->ring, c->flat + (SIZE_T)a * (SIZE_T)c->bytes, (SIZE_T)(n - a) * (SIZE_T)c->bytes); }
	SndRtxLock(RXSND_OUT, TRUE);
	c->wr += n;
	SndRtxLock(RXSND_OUT, FALSE);
	c->pending = FALSE;
	return S_OK;
}
static const IAudioRenderClientVtbl re_table = { re_query, re_add, re_release, re_get, re_put };

/* ---- IAudioCaptureClient ---------------------------------------------------------------------------------------------------- */

SHARED(ca, IAudioCaptureClient, k, IID_IAudioCaptureClient)
static UINT32 packet(const struct client *c) { UINT32 n = (UINT32)(c->wr - c->rd), p = (UINT32)c->conv.rate / 100; return min(n, p); }
static HRESULT WINAPI ca_get(IAudioCaptureClient *t, BYTE **o, UINT32 *n, DWORD *fl, UINT64 *pos, UINT64 *qpc)
{
	struct client *c = OF(t, k);
	if (!o || !n || !fl) return E_POINTER;
	*o = NULL;
	*n = 0;
	*fl = 0;
	if (c->pending) return AUDCLNT_E_OUT_OF_ORDER;
	SndRtxLock(DEV(c), TRUE);
	UINT32 k = packet(c), at = (UINT32)(c->rd % c->cap);
	if (k) {
		c->pending = TRUE;
		c->out = k;
		if (at + k > c->cap) { UINT32 a = c->cap - at; memcpy(c->flat, c->ring + (SIZE_T)at * (SIZE_T)c->bytes, (SIZE_T)a * (SIZE_T)c->bytes); memcpy(c->flat + (SIZE_T)a * (SIZE_T)c->bytes, c->ring, (SIZE_T)(k - a) * (SIZE_T)c->bytes); *o = c->flat; }
		else *o = c->ring + (SIZE_T)at * (SIZE_T)c->bytes;
		*n = k;
		if (c->gap) { *fl |= AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY; c->gap = FALSE; }
		if (pos) *pos = c->rd;
		if (qpc) *qpc = c->when - (c->wr - c->rd) * 10000000 / (UINT64)c->conv.rate;
	}
	SndRtxLock(DEV(c), FALSE);
	return k ? S_OK : AUDCLNT_S_BUFFER_EMPTY;
}
static HRESULT WINAPI ca_put(IAudioCaptureClient *t, UINT32 n)
{
	struct client *c = OF(t, k);
	if (!c->pending) return n ? AUDCLNT_E_OUT_OF_ORDER : S_OK;
	if (n && n != c->out) return AUDCLNT_E_INVALID_SIZE;
	SndRtxLock(DEV(c), TRUE);
	c->rd += n;
	c->pending = FALSE;
	SndRtxLock(DEV(c), FALSE);
	return S_OK;
}
static HRESULT WINAPI ca_next(IAudioCaptureClient *t, UINT32 *n) { struct client *c = OF(t, k); if (!n) return E_POINTER; SndRtxLock(DEV(c), TRUE); *n = packet(c); SndRtxLock(DEV(c), FALSE); return S_OK; }
static const IAudioCaptureClientVtbl ca_table = { ca_query, ca_add, ca_release, ca_get, ca_put, ca_next };

/* ---- IAudioClock: bytes of the format, as Windows counts in shared mode ------------------------------------------------------- */

static HRESULT WINAPI ck_query(IAudioClock *t, REFIID i, void **o) { if (!o) return E_POINTER; *o = NULL; if (SAME(i, &IID_IAudioClock2)) return got(o, &OF(t, clk)->clk2); return SAME(i, &IID_IUnknown) || SAME(i, &IID_IAudioClock) ? got(o, t) : E_NOINTERFACE; }
static ULONG WINAPI ck_add(IAudioClock *t) { return cl_add(&OF(t, clk)->c); }
static ULONG WINAPI ck_release(IAudioClock *t) { return cl_release(&OF(t, clk)->c); }
static HRESULT WINAPI ck_freq(IAudioClock *t, UINT64 *f) { struct client *c = OF(t, clk); if (!f) return E_POINTER; *f = (UINT64)c->conv.rate * (UINT64)c->bytes; return S_OK; }
static HRESULT WINAPI ck_pos(IAudioClock *t, UINT64 *p, UINT64 *q)
{
	struct client *c = OF(t, clk);
	if (!p) return E_POINTER;
	SndRtxLock(DEV(c), TRUE);
	*p = (UINT64)heard(c) * (UINT64)c->bytes;
	if (q) *q = stamp();
	SndRtxLock(DEV(c), FALSE);
	return S_OK;
}
static HRESULT WINAPI ck_char(IAudioClock *t, DWORD *f) { UNUSED(t); if (!f) return E_POINTER; *f = AUDIOCLOCK_CHARACTERISTIC_FIXED_FREQ; return S_OK; }
static const IAudioClockVtbl ck_table = { ck_query, ck_add, ck_release, ck_freq, ck_pos, ck_char };
static HRESULT WINAPI c2_query(IAudioClock2 *t, REFIID i, void **o) { return SAME(i, &IID_IAudioClock2) ? got(o, t) : ck_query(&OF(t, clk2)->clk, i, o); }
static ULONG WINAPI c2_add(IAudioClock2 *t) { return cl_add(&OF(t, clk2)->c); }
static ULONG WINAPI c2_release(IAudioClock2 *t) { return cl_release(&OF(t, clk2)->c); }
static HRESULT WINAPI c2_pos(IAudioClock2 *t, UINT64 *p, UINT64 *q) { struct client *c = OF(t, clk2); HRESULT r = ck_pos(&c->clk, p, q); if (SUCCEEDED(r)) *p /= (UINT64)c->bytes; return r; }
static const IAudioClock2Vtbl c2_table = { c2_query, c2_add, c2_release, c2_pos };

/* ---- IAudioStreamVolume --------------------------------------------------------------------------------------------------------- */

SHARED(vo, IAudioStreamVolume, sv, IID_IAudioStreamVolume)
static HRESULT WINAPI vo_count(IAudioStreamVolume *t, UINT32 *n) { if (!n) return E_POINTER; *n = (UINT32)OF(t, sv)->conv.ch; return S_OK; }
static HRESULT WINAPI vo_set(IAudioStreamVolume *t, UINT32 i, const float v) { struct client *c = OF(t, sv); if (i >= (UINT32)c->conv.ch || v < 0 || v > 1) return E_INVALIDARG; c->vol[i] = v; gains(c); return S_OK; }
static HRESULT WINAPI vo_get(IAudioStreamVolume *t, UINT32 i, float *v) { struct client *c = OF(t, sv); if (!v) return E_POINTER; if (i >= (UINT32)c->conv.ch) return E_INVALIDARG; *v = c->vol[i]; return S_OK; }
static HRESULT WINAPI vo_setall(IAudioStreamVolume *t, UINT32 n, const float *v) { struct client *c = OF(t, sv); if (!v) return E_POINTER; if (n != (UINT32)c->conv.ch) return E_INVALIDARG; for (UINT32 i = 0; i < n; i++) if (v[i] < 0 || v[i] > 1) return E_INVALIDARG; for (UINT32 i = 0; i < n; i++) c->vol[i] = v[i]; gains(c); return S_OK; }
static HRESULT WINAPI vo_getall(IAudioStreamVolume *t, UINT32 n, float *v) { struct client *c = OF(t, sv); if (!v) return E_POINTER; if (n != (UINT32)c->conv.ch) return E_INVALIDARG; for (UINT32 i = 0; i < n; i++) v[i] = c->vol[i]; return S_OK; }
static const IAudioStreamVolumeVtbl vo_table = { vo_query, vo_add, vo_release, vo_count, vo_set, vo_get, vo_setall, vo_getall };

HRESULT client_new(int dir, REFIID i, void **o)
{
	struct client *c = mem_get(sizeof *c);
	*o = NULL;
	if (!c) return E_OUTOFMEMORY;
	c->c.lpVtbl = &cl_table;
	c->r.lpVtbl = &re_table;
	c->k.lpVtbl = &ca_table;
	c->clk.lpVtbl = &ck_table;
	c->clk2.lpVtbl = &c2_table;
	c->sv.lpVtbl = &vo_table;
	c->refs = 1;
	c->dir = dir;
	for (int k = 0; k < 8; k++) c->vol[k] = 1;
	EnterCriticalSection(&list_lock);
	c->next = all;
	all = c;
	LeaveCriticalSection(&list_lock);
	HRESULT r = cl_query(&c->c, i, o);
	cl_release(&c->c);
	return r;
}
