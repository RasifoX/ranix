/* SPDX-License-Identifier: EUPL-1.2 */
/* core.c: the sound thread, and formats */
#include "nt.h"
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
#include "guidll.h"
#include "rxsnd.h"
#define SNDCORE_SELF
#include "sndcore.h"

__declspec(dllimport) double sin(double), cos(double);             /* msvcrt */

static const rx_snd_t *api;
struct engine {
	int dir;
	CRITICAL_SECTION lock;
	SNDSRC *list;
	HANDLE wake;
	BOOL alive;                             /* the thread runs */
	int nrun;
	rx_sndfmt f;                            /* of the mix: floats */
	LONG64 tick;                            /* performance counter when delay was read */
	int delay;
	LONG64 total;                           /* frames mixed */
	float master, peak;
};
static struct engine eng[2] = {
	{ .dir = RXSND_OUT, .lock = { .DebugInfo = (void *)-1, .LockCount = -1 }, .f = { 48000, 2, RXSND_FLOAT, 480, 1440 }, .master = 1 },
	{ .dir = RXSND_IN, .lock = { .DebugInfo = (void *)-1, .LockCount = -1 }, .f = { 48000, 2, RXSND_FLOAT, 480, 4800 }, .master = 1 },
};
static LONG64 freq;

static BOOL ready(void)
{
	static LONG state;                      /* 0 = nobody asked, 1 = being loaded, 2 = done */
	if (InterlockedCompareExchange(&state, 1, 0) == 0) {
		PVOID l = RtxUnixOpen("win_snd.so");
		const rx_snd_t *(RX_SYSV *get)(void) = NULL;
		if (l) UNIXSYM(l, get, "rx_snd");
		LARGE_INTEGER q;
		QueryPerformanceFrequency(&q);
		freq = q.QuadPart;
		if (get) api = get();
		InterlockedExchange(&state, 2);
	}
	while (InterlockedCompareExchange(&state, 2, 2) == 1) Sleep(1);
	return api != NULL;
}
static LONG64 now(void) { LARGE_INTEGER q; QueryPerformanceCounter(&q); return q.QuadPart; }

BOOL WINAPI SndRtxName(int dir, WCHAR *out, int n)
{
	/* a program that lists devices asks several times in a row */
	static struct { ULONGLONG when; int there; char name[200]; } seen[2];
	static CRITICAL_SECTION l = { .DebugInfo = (void *)-1, .LockCount = -1 };
	if (!ready()) return FALSE;
	EnterCriticalSection(&l);
	ULONGLONG t = GetTickCount64();
	if (!seen[dir].when || t - seen[dir].when > (seen[dir].there ? 10000 : 1000)) { seen[dir].there = eng[dir].alive && eng[dir].nrun && seen[dir].there ? 1 : api->there(dir, seen[dir].name, sizeof seen[dir].name); seen[dir].when = t ? t : 1; }
	BOOL r = seen[dir].there;
	if (out && n > 0) { *out = 0; if (r) MultiByteToWideChar(CP_UTF8, 0, seen[dir].name, -1, out, n); out[n - 1] = 0; }
	LeaveCriticalSection(&l);
	return r;
}
BOOL WINAPI SndRtxThere(int dir) { return SndRtxName(dir, NULL, 0); }
void WINAPI SndRtxFormat(int dir, int *rate, int *ch, int *period) { if (rate) *rate = eng[dir].f.rate; if (ch) *ch = eng[dir].f.channels; if (period) *period = eng[dir].f.period; }
void WINAPI SndRtxLock(int dir, BOOL on) { if (on) EnterCriticalSection(&eng[dir].lock); else LeaveCriticalSection(&eng[dir].lock); }
float WINAPI SndRtxMaster(int dir, float v) { if (v >= 0) eng[dir].master = v > 1 ? 1 : v; return eng[dir].master; }
float WINAPI SndRtxPeak(int dir) { return eng[dir].alive ? eng[dir].peak : 0; }
LONG64 WINAPI SndRtxMixed(int dir) { return eng[dir].total; }
double WINAPI SndRtxHeard(int dir)
{
	const struct engine *e = &eng[dir];
	if (!e->tick || !freq) return (double)e->total;
	double left = e->delay - (double)(now() - e->tick) / (double)freq * e->f.rate;
	return (double)e->total - (left < 0 ? 0 : left);
}

/* ---- the thread ------------------------------------------------------------------------------------------------ */

static void to_device(const float *m, void *o, int n, int fmt, float g)
{
	if (fmt == RXSND_FLOAT) { float *p = o; for (int i = 0; i < n; i++) { float v = m[i] * g; p[i] = v > 1 ? 1 : v < -1 ? -1 : v; } }
	else if (fmt == RXSND_S32) { int *p = o; for (int i = 0; i < n; i++) { float v = m[i] * g; p[i] = v >= 1 ? 0x7fffffff : v <= -1 ? (int)0x80000000 : (int)(v * 2147483648.0); } }
	else { short *p = o; for (int i = 0; i < n; i++) { float v = m[i] * g * 32768.f; p[i] = v >= 32767 ? 32767 : v <= -32768 ? -32768 : (short)__builtin_ia32_cvtss2si((__v4sf){ v }); } }
}
static void from_device(const void *i, float *o, int n, int fmt, float g)
{
	if (fmt == RXSND_FLOAT) { const float *p = i; for (int k = 0; k < n; k++) o[k] = p[k] * g; }
	else if (fmt == RXSND_S32) { const int *p = i; for (int k = 0; k < n; k++) o[k] = (float)p[k] * g / 2147483648.f; }
	else { const short *p = i; for (int k = 0; k < n; k++) o[k] = p[k] * g / 32768.f; }
}
static DWORD WINAPI engine_thread(void *arg)
{
	struct engine *e = arg;
	const int n = e->f.period, ch = e->f.channels, rate = e->f.rate;
	void *h = NULL;
	rx_sndfmt d = e->f;
	float *mix = mem_get((SIZE_T)n * 8 * sizeof *mix), *dev = mem_get((SIZE_T)n * 8 * sizeof *dev);
	int idle = 0, gaps = 0, length = e->f.buffer;
	ULONGLONG retry = 0, first_gap = 0;
	LONG64 clock = now();
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
	api->urgent();
	for (;;) {
		if (!h && GetTickCount64() >= retry) {
			d = e->f;
			d.buffer = length;
			h = api->open(e->dir, &d);
			/* the mix is what programs were told; a device that wants something else gets no sound rather than a wrong one */
			if (h && (d.rate != rate || d.channels != ch)) { if (RtxTrace()) RtxLog("sound: the device wants %d Hz, %d channels", d.rate, d.channels); api->close(h); h = NULL; }
			retry = GetTickCount64() + 500;
			gaps = 0;
			clock = now();
		}
		BOOL ok = TRUE;
		if (h) ok = e->dir == RXSND_OUT ? api->room(h, n) >= 0 : api->read(h, dev, n) == n;
		else {
			/* no device: time goes on, as if somebody listened */
			clock += freq * n / rate;
			LONG64 left = clock - now();
			if (left > 0) Sleep((DWORD)(left * 1000 / freq) + 1); else if (left < -freq / 2) clock = now();
		}
		if (!ok) { api->close(h); h = NULL; retry = GetTickCount64() + 200; clock = now(); continue; }
		if (e->dir == RXSND_IN) { if (h) from_device(dev, mix, n * ch, d.format, e->master); else memset(mix, 0, (SIZE_T)(n * ch) * sizeof *mix); }
		else memset(mix, 0, (SIZE_T)(n * ch) * sizeof *mix);

		EnterCriticalSection(&e->lock);
		e->total += n;
		for (SNDSRC *s = e->list, *next; s; s = next) { next = s->next; s->period(s, mix, n, ch, rate); }
		idle = e->nrun ? 0 : idle + 1;
		if (idle > 200) { e->alive = FALSE; e->tick = 0; LeaveCriticalSection(&e->lock); break; }
		float top = 0;
		for (int i = 0; i < n * ch; i++) { float v = mix[i] < 0 ? -mix[i] : mix[i]; if (v > top) top = v; }
		e->peak = top;
		if (h && e->dir == RXSND_OUT) { to_device(mix, dev, n * ch, d.format, e->master); ok = api->write(h, dev, n) == n; }
		e->delay = h ? api->delay(h) : 0;
		e->tick = now();
		LeaveCriticalSection(&e->lock);
		if (!ok) { api->close(h); h = NULL; retry = GetTickCount64() + 200; clock = now(); continue; }

		/* it runs dry again and again: a longer buffer, later but whole */
		int g = h ? api->gaps(h) : 0;
		if (g != gaps) {
			ULONGLONG t = GetTickCount64();
			if (t - first_gap > 10000) first_gap = t; else if (g >= 3 && length < 6 * e->f.buffer && e->dir == RXSND_OUT) { length *= 2; if (RtxTrace()) RtxLog("sound: runs dry, buffer now %d frames", length); api->close(h); h = NULL; retry = 0; first_gap = t; }
			gaps = h ? g : 0;
		}
	}
	if (h) api->close(h);
	mem_put(mix);
	mem_put(dev);
	return 0;
}
BOOL WINAPI SndRtxStart(int dir, SNDSRC *s)
{
	struct engine *e = &eng[dir];
	if (!ready()) return FALSE;
	EnterCriticalSection(&e->lock);
	if (!s->on) { SNDSRC **p = &e->list; if (s->late) while (*p) p = &(*p)->next; s->on = 1; s->next = *p; *p = s; e->nrun++; }
	if (!e->alive) { HANDLE t = CreateThread(NULL, 256 << 10, engine_thread, e, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL); e->alive = t != NULL; if (t) CloseHandle(t); }
	BOOL r = e->alive;
	LeaveCriticalSection(&e->lock);
	return r;
}
void WINAPI SndRtxStop(int dir, SNDSRC *s)
{
	struct engine *e = &eng[dir];
	EnterCriticalSection(&e->lock);
	if (s->on) { for (SNDSRC **p = &e->list; *p; p = &(*p)->next) if (*p == s) { *p = s->next; break; } s->on = 0; s->next = NULL; e->nrun--; }
	LeaveCriticalSection(&e->lock);
}

/* ---- formats ----------------------------------------------------------------------------------------------------------- */

static float alaw(BYTE b) { b ^= 0x55; int s = b >> 4 & 7, m = (b & 15) << 4 | 8; if (s) m = (m | 0x100) << (s - 1); return (b & 0x80 ? m : -m) / 32768.f; }
static float mulaw(BYTE b) { b = (BYTE)~b; int m = (((b & 15) << 3 | 0x84) << (b >> 4 & 7)) - 0x84; return (b & 0x80 ? -m : m) / 32768.f; }
static float sample(const BYTE *p, int kind)
{
	short s; int i; float f; double d;
	switch (kind) {
	case SND_U8: return (*p - 128) / 128.f;
	case SND_S16: memcpy(&s, p, 2); return s / 32768.f;
	case SND_S24: return (float)((int)((unsigned)p[0] << 8 | (unsigned)p[1] << 16 | (unsigned)p[2] << 24) / 2147483648.0);
	case SND_S32: case SND_S24IN32: memcpy(&i, p, 4); return (float)(i / 2147483648.0);
	case SND_F32: memcpy(&f, p, 4); return f;
	case SND_F64: memcpy(&d, p, 8); return (float)d;
	case SND_ALAW: return alaw(*p);
	}
	return mulaw(*p);
}
static void put_sample(BYTE *p, int kind, float v)
{
	v = v > 1 ? 1 : v < -1 ? -1 : v;
	double w = v * 2147483648.0;
	int i = w >= 2147483647.0 ? 0x7fffffff : (int)w;
	short s = (short)(i >> 16);
	switch (kind) {
	case SND_U8: *p = (BYTE)((i >> 24) + 128); break;
	case SND_S16: memcpy(p, &s, 2); break;
	case SND_S24: p[0] = (BYTE)(i >> 8); p[1] = (BYTE)(i >> 16); p[2] = (BYTE)(i >> 24); break;
	case SND_S32: case SND_S24IN32: memcpy(p, &i, 4); break;
	case SND_F32: memcpy(p, &v, 4); break;
	case SND_F64: { double d = v; memcpy(p, &d, 8); break; }
	default: *p = 0xd5;
	}
}

/* where a speaker's sound goes on two channels */
static void two(DWORD spk, float *l, float *r)
{
	static const struct { DWORD s; float l, r; } t[] = {
		{ SPEAKER_FRONT_LEFT, 1, 0 }, { SPEAKER_FRONT_RIGHT, 0, 1 }, { SPEAKER_FRONT_CENTER, .7071f, .7071f }, { SPEAKER_LOW_FREQUENCY, .3f, .3f }, { SPEAKER_BACK_LEFT, .7071f, 0 }, { SPEAKER_BACK_RIGHT, 0, .7071f },
		{ SPEAKER_FRONT_LEFT_OF_CENTER, .9f, .3f }, { SPEAKER_FRONT_RIGHT_OF_CENTER, .3f, .9f }, { SPEAKER_BACK_CENTER, .5f, .5f }, { SPEAKER_SIDE_LEFT, .7071f, 0 }, { SPEAKER_SIDE_RIGHT, 0, .7071f } };
	for (int i = 0; i < COUNT(t); i++) if (t[i].s == spk) { *l = t[i].l; *r = t[i].r; return; }
	*l = *r = .5f;
}
static DWORD usual_mask(int ch)
{
	static const DWORD m[9] = { 0, 4, 3, 7, 0x33, 0x37, 0x3f, 0x13f, 0x63f };
	return ch <= 8 ? m[ch] : 0;
}
static void make_map(SNDCONV *c, BOOL in)
{
	memset(c->map, 0, sizeof c->map);
	DWORD m = c->mask ? c->mask : usual_mask(c->ch), k = m;
	if (c->ch == 1 && !in) { for (int o = 0; o < c->och; o++) c->map[0][o] = o < 2 || c->och == 1 ? 1 : 0; return; }
	if (in) { for (int i = 0; i < c->ch; i++) for (int o = 0; o < c->och; o++) c->map[i][o] = c->ch == 1 ? 1.f / (float)c->och : i == o || (c->och == 1 && i < 2) ? 1 : 0; return; }
	for (int i = 0; i < c->ch; i++) {
		DWORD spk = k & -k;
		k &= k - 1;
		if (c->och == 1) { float l, r; two(spk, &l, &r); c->map[i][0] = (l + r) / 2; }
		else if (c->och == 2) two(spk, &c->map[i][0], &c->map[i][1]);
		else if (i < c->och) c->map[i][i] = 1;
	}
	/* several loud channels must not clip together: 5.1 is made a little quieter */
	if (c->och == 2 && c->ch > 2) {
		float l = 0, r = 0;
		for (int i = 0; i < c->ch; i++) { l += c->map[i][0]; r += c->map[i][1]; }
		float top = l > r ? l : r;
		if (top > 1.5f) for (int i = 0; i < c->ch; i++) { c->map[i][0] *= 1.5f / top; c->map[i][1] *= 1.5f / top; }
	}
}

#define PHASES 256
/* a low-pass between two rates: sinc in a Blackman window, one row of taps for each of 256 places between two frames */
static BOOL make_filter(SNDCONV *c, double cut)
{
	double w = 1;
	while (w * cut < 1) w *= 1.25;
	c->taps = (int)(16 * w) * 2;
	if (c->taps > 512) c->taps = 512;
	c->taps = (c->taps + 3) & ~3;
	c->win = mem_raw((SIZE_T)(PHASES + 1) * (SIZE_T)c->taps * sizeof *c->win);
	if (!c->win) return FALSE;
	const double pi = 3.14159265358979323846;
	for (int p = 0; p <= PHASES; p++) {
		float *r = c->win + p * c->taps;
		double sum = 0;
		for (int t = 0; t < c->taps; t++) {
			double x = t - c->taps / 2 + 1 - (double)p / PHASES, u = x / (c->taps / 2.0), v = x == 0 ? cut : sin(pi * x * cut) / (pi * x);
			double b = u <= -1 || u >= 1 ? 0 : .42 + .5 * cos(pi * u) + .08 * cos(2 * pi * u);
			r[t] = (float)(v * b);
			sum += v * b;
		}
		for (int t = 0; t < c->taps; t++) r[t] = (float)(r[t] / sum);
	}
	return TRUE;
}
static int kind_of(const WAVEFORMATEX *f, DWORD *mask)
{
	WORD tag = f->wFormatTag, bits = f->wBitsPerSample, valid = bits;
	*mask = 0;
	if (tag == WAVE_FORMAT_EXTENSIBLE) {
		const WAVEFORMATEXTENSIBLE *x = (const WAVEFORMATEXTENSIBLE *)f;
		static const GUID base = { 0, 0, 0x10, { 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71 } };
		if (f->cbSize < 22 || memcmp((const BYTE *)&x->SubFormat + 4, (const BYTE *)&base + 4, 12)) return -1;
		tag = (WORD)x->SubFormat.Data1;
		if (x->Samples.wValidBitsPerSample) valid = x->Samples.wValidBitsPerSample;
		*mask = x->dwChannelMask;
	}
	if (tag == WAVE_FORMAT_PCM) return bits == 8 ? SND_U8 : bits == 16 ? SND_S16 : bits == 24 ? SND_S24 : bits == 32 ? valid == 24 ? SND_S24IN32 : SND_S32 : -1;
	if (tag == WAVE_FORMAT_IEEE_FLOAT) return bits == 32 ? SND_F32 : bits == 64 ? SND_F64 : -1;
	return bits != 8 ? -1 : tag == WAVE_FORMAT_ALAW ? SND_ALAW : tag == WAVE_FORMAT_MULAW ? SND_MULAW : -1;
}
void WINAPI SndRtxConvReset(SNDCONV *c)
{
	c->at = 0;
	c->have = 0;
	/* silence before the first frame, so that it is not cut */
	if (c->win) { c->have = c->taps / 2 - 1; memset(c->hist, 0, (SIZE_T)c->have * 8 * sizeof *c->hist); }
}
BOOL WINAPI SndRtxConvOpen(SNDCONV *c, const WAVEFORMATEX *f, int dir)
{
	static const BYTE size[] = { 1, 2, 3, 4, 4, 8, 1, 1, 4 };
	memset(c, 0, sizeof *c);
	c->kind = kind_of(f, &c->mask);
	c->ch = f->nChannels;
	c->rate = (int)f->nSamplesPerSec;
	if (c->kind < 0 || c->ch < 1 || c->ch > 8 || c->rate < 1000 || c->rate > 768000) return FALSE;
	c->bytes = size[c->kind] * c->ch;
	if (f->nBlockAlign != c->bytes) return FALSE;
	c->och = eng[dir].f.channels;
	c->orate = eng[dir].f.rate;
	for (int i = 0; i < 8; i++) c->gain[i] = 1;
	make_map(c, dir == RXSND_IN);
	int from = dir == RXSND_IN ? c->orate : c->rate, to = dir == RXSND_IN ? c->rate : c->orate;
	c->step = (double)from / to;
	if (from != to && !make_filter(c, from > to ? .95 * to / from : .95)) return FALSE;
	c->room = 4096;
	c->hist = mem_raw((SIZE_T)c->room * 8 * sizeof *c->hist);
	if (!c->hist) { SndRtxConvClose(c); return FALSE; }
	SndRtxConvReset(c);
	return TRUE;
}
void WINAPI SndRtxConvClose(SNDCONV *c) { mem_put(c->win); mem_put(c->hist); c->win = c->hist = NULL; }

static BOOL hist_room(SNDCONV *c, int k)
{
	if (c->have + k <= c->room) return TRUE;
	int r = (c->have + k) * 2;
	float *h = mem_grow(c->hist, (SIZE_T)r * 8 * sizeof *h);
	if (!h) return FALSE;
	c->hist = h;
	c->room = r;
	return TRUE;
}
/* the filter over ch channels at place at of hist, times one */
static inline void taps_over(const SNDCONV *c, int ch, double at, float *o)
{
	typedef float v4 __attribute__((vector_size(16), aligned(4)));
	int i = (int)at, p = (int)((at - i) * PHASES + .5);
	const float *w = c->win + p * c->taps, *h = c->hist + i * ch;
	if (ch == 2) {
		v4 s = { 0 };
		for (int t = 0; t < c->taps; t += 2) { v4 k = { w[t], w[t], w[t + 1], w[t + 1] }; s += k * *(const v4 *)(h + 2 * t); }
		o[0] = s[0] + s[2];
		o[1] = s[1] + s[3];
		return;
	}
	for (int k = 0; k < ch; k++) { float s = 0; for (int t = 0; t < c->taps; t++) s += w[t] * h[t * ch + k]; o[k] = s; }
}
static void hist_drop(SNDCONV *c, int ch)
{
	int k = (int)c->at;
	if (k <= 0) return;
	if (k > c->have) k = c->have;
	memmove(c->hist, c->hist + k * ch, (SIZE_T)((c->have - k) * ch) * sizeof *c->hist);
	c->have -= k;
	c->at -= k;
}
int WINAPI SndRtxConvNeed(SNDCONV *c, int n)
{
	if (!c->win) return n;
	if (n <= 0) return 0;
	int last = (int)(c->at + c->step * (n - 1)) + c->taps, k = last - c->have;
	return k < 0 ? 0 : k;
}
int WINAPI SndRtxConvMix(SNDCONV *c, const void *in, int k, float *mix, int n)
{
	const BYTE *p = in;
	const int och = c->och, one = c->bytes / c->ch;
	if (!hist_room(c, k)) return 0;
	float *h = c->hist + c->have * och, m[8][8];
	for (int i = 0; i < c->ch; i++) for (int o = 0; o < och; o++) m[i][o] = c->map[i][o] * c->gain[i];
	if (c->ch == 2 && och == 2 && !m[0][1] && !m[1][0] && (c->kind == SND_F32 || c->kind == SND_S16)) {
		/* the usual case */
		if (c->kind == SND_F32) for (int i = 0; i < k; i++) { float v[2]; memcpy(v, p + 8 * i, 8); h[2 * i] = v[0] * m[0][0]; h[2 * i + 1] = v[1] * m[1][1]; }
		else { float a = m[0][0] / 32768.f, b = m[1][1] / 32768.f; for (int i = 0; i < k; i++) { short v[2]; memcpy(v, p + 4 * i, 4); h[2 * i] = v[0] * a; h[2 * i + 1] = v[1] * b; } }
	} else for (int i = 0; i < k; i++, h += och) {
		for (int o = 0; o < och; o++) h[o] = 0;
		for (int q = 0; q < c->ch; q++, p += one) { float v = sample(p, c->kind); for (int o = 0; o < och; o++) h[o] += v * m[q][o]; }
	}
	c->have += k;
	int done = 0;
	if (!c->win) {
		done = min(n, c->have);
		for (int i = 0; i < done * och; i++) mix[i] += c->hist[i];
		c->at = done;
	} else for (; done < n && (int)c->at + c->taps <= c->have; done++, c->at += c->step) { float v[8]; taps_over(c, och, c->at, v); for (int o = 0; o < och; o++) mix[done * och + o] += v[o]; }
	hist_drop(c, och);
	return done;
}
int WINAPI SndRtxConvTake(SNDCONV *c, const float *in, int n, void *out, int room)
{
	BYTE *p = out;
	const int one = c->bytes / c->ch;
	if (!hist_room(c, n)) return 0;
	/* here hist has the program's channels */
	float *h = c->hist + c->have * c->ch;
	for (int i = 0; i < n; i++, h += c->ch, in += c->och) for (int q = 0; q < c->ch; q++) { float v = 0; for (int o = 0; o < c->och; o++) v += in[o] * c->map[q][o]; h[q] = v * c->gain[q]; }
	c->have += n;
	int done = 0;
	if (!c->win) { done = min(room, c->have); for (int i = 0; i < done * c->ch; i++, p += one) put_sample(p, c->kind, c->hist[i]); c->at = done; }
	else for (; done < room && (int)c->at + c->taps <= c->have; done++, c->at += c->step) { float v[8]; taps_over(c, c->ch, c->at, v); for (int q = 0; q < c->ch; q++, p += one) put_sample(p, c->kind, v[q]); }
	hist_drop(c, c->ch);
	return done;
}
