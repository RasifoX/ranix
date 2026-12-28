/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * synth.c: General MIDI without any recorded sounds: frequency modulation of
 * two sine waves for each voice, noise for drums. The 128 programs come in 16
 * families of 8 (General MIDI level 1), each with a timbre of its own.
 */
#include "mm.h"
#include "synth.h"

__declspec(dllimport) double sin(double), pow(double, double), exp(double);        /* msvcrt */
static float wave[1025], freq[128];
static LONG made;
static void tables(void)
{
	if (made) return;
	for (int i = 0; i <= 1024; i++) wave[i] = (float)sin(i * 6.283185307179586 / 1024);
	for (int i = 0; i < 128; i++) freq[i] = (float)(440 * pow(2, (i - 69) / 12.0));
	InterlockedExchange(&made, 1);
}
/* sine of a phase in turns */
static inline float wav(float p) { p = (p - (float)(int)p) * 1024; if (p < 0) p += 1024; int i = (int)p; float f = p - (float)i; return wave[i] + (wave[i + 1] - wave[i]) * f; }

/* ratio = modulator to carrier; idx = depth in turns, falling with idxt seconds; times in seconds; sus = level while the key is down */
struct patch { float ratio, idx, idxt, att, dec, sus, rel, fb, vol; };
static const struct patch family[16] = {
	{ 1, .30f, .9f, .002f, 2.6f, 0, .22f, 0, .62f },          /* piano */
	{ 3.5f, .42f, .25f, .001f, 1.2f, 0, .5f, 0, .52f },       /* chromatic percussion */
	{ 2, .14f, 90, .008f, 90, 1, .06f, .05f, .40f },          /* organ */
	{ 1, .36f, .5f, .002f, 1.6f, 0, .12f, .04f, .60f },       /* guitar */
	{ 1, .34f, .35f, .003f, 2.2f, .25f, .08f, .03f, .80f },   /* bass */
	{ 1, .24f, 90, .07f, 90, .92f, .16f, .06f, .44f },        /* strings, alone */
	{ 1, .20f, 90, .11f, 90, .95f, .30f, .07f, .42f },        /* strings, many */
	{ 1, .44f, 90, .03f, 90, .85f, .09f, .02f, .46f },        /* brass */
	{ 1, .38f, 90, .025f, 90, .88f, .08f, .03f, .42f },       /* reed */
	{ 2, .06f, 90, .035f, 90, .90f, .10f, .01f, .50f },       /* pipe */
	{ 1, .60f, 90, .004f, 90, .85f, .10f, .11f, .34f },       /* synth lead */
	{ .5f, .22f, 6, .20f, 90, .85f, .60f, .05f, .38f },       /* synth pad */
	{ 1.41f, .40f, 3, .06f, 8, .5f, .8f, .03f, .34f },        /* synth effects */
	{ 2.7f, .30f, .3f, .002f, 1.1f, 0, .15f, .02f, .52f },    /* ethnic */
	{ 1.6f, .55f, .15f, .001f, .5f, 0, .2f, .05f, .60f },     /* percussive */
	{ .7f, 1.2f, 4, .05f, 5, .6f, .5f, .2f, .26f },           /* effects */
};
/* what the eight of a family differ in: times ratio, depth, length */
static const float kind[8][3] = { { 1, 1, 1 }, { 1, 1.35f, .9f }, { 2, .8f, 1 }, { 3, .7f, .8f }, { 1, .6f, 1.25f }, { 2, 1.2f, .7f }, { 4, .5f, .6f }, { 1, 1.7f, .5f } };

void synth_reset(struct synth *s, BOOL all)
{
	tables();
	memset(s->v, 0, sizeof s->v);
	for (int i = 0; i < 16; i++) {
		BYTE p = s->c[i].prog;
		s->c[i] = (struct chan){ .prog = all ? 0 : p, .vol = 100, .expr = 127, .pan = 64, .rpnl = 127, .rpnh = 127, .range = 2, .fine = 0, .bend = 0 };
	}
	if (all) s->master = 1;
	s->seed = 0x2f6e2b1;
}
static float square(int v) { float f = (float)v / 127; return f * f; }
static void loud(struct synth *s, struct voice *v)
{
	const struct chan *c = &s->c[v->ch];
	float g = square(c->vol) * square(c->expr) * .23f, p = (float)c->pan / 127;
	v->l = g * wav((1 - p) * .25f);
	v->r = g * wav(p * .25f);
}
static float pitch(const struct synth *s, const struct voice *v) { const struct chan *c = &s->c[v->ch]; float n = (float)c->bend / 8192 * (float)(c->range + c->fine / 100.0); return n == 0 ? 1 : (float)pow(2, n / 12); }
static void tune(struct synth *s, struct voice *v)
{
	if (v->drum) return;
	const struct patch *f = &family[v->prog >> 3];
	float hz = freq[v->note] * pitch(s, v);
	v->step = hz / (float)s->rate;
	v->mstep = v->step * f->ratio * kind[v->prog & 7][0];
	/* above half the rate a modulator only makes noise */
	if (v->mstep > .45f) v->mstep = v->step;
}
static float fall(float seconds, int rate) { return seconds > 50 ? 1 : (float)exp(-1.0 / (seconds * .35 * rate)); }

static void drum_on(struct synth *s, struct voice *v, int note)
{
	/* tone in Hz, its fall, share of noise, length in seconds, how bright the noise is (0..1), loudness */
	struct { float hz, sweep, noise, len, hp, vol; } d = { 180, .9998f, .5f, .15f, .5f, .5f };
	#define D(...) d = (__typeof__(d)){ __VA_ARGS__ }; break
	switch (note) {
	case 35: case 36: D(118, .99955f, .03f, .22f, .1f, 1.5f);
	case 37: D(820, 1, .35f, .035f, .7f, .7f);
	case 38: case 40: D(195, .9998f, .72f, .17f, .45f, .95f);
	case 39: D(900, 1, .95f, .11f, .5f, .7f);
	case 41: case 43: D(note == 41 ? 92 : 112, .99985f, .06f, .33f, .2f, 1.15f);
	case 45: case 47: D(note == 45 ? 135 : 160, .99985f, .06f, .29f, .2f, 1.1f);
	case 48: case 50: D(note == 48 ? 190 : 230, .99985f, .06f, .25f, .2f, 1.05f);
	case 42: case 44: D(0, 1, 1, .045f, .97f, .45f);
	case 46: D(0, 1, 1, .32f, .97f, .42f);
	case 49: case 57: D(0, 1, 1, 1.25f, .86f, .55f);
	case 51: case 59: D(0, 1, 1, .7f, .97f, .28f);
	case 52: case 55: D(0, 1, 1, .6f, .8f, .5f);
	case 53: D(1650, 1, .25f, .45f, .9f, .35f);
	case 54: D(0, 1, 1, .1f, .98f, .4f);
	case 56: D(560, 1, .05f, .14f, .5f, .55f);
	case 60: case 61: case 62: case 63: case 64: D(note < 62 ? 330 - (float)(note - 60) * 90 : 240 - (float)(note - 62) * 25, .9999f, .04f, .13f, .3f, .8f);
	case 65: case 66: D(note == 65 ? 420 : 310, .9999f, .1f, .2f, .5f, .7f);
	case 67: case 68: D(note == 67 ? 900 : 680, 1, .02f, .13f, .5f, .5f);
	case 69: case 70: case 82: D(0, 1, 1, .04f, .95f, .35f);
	case 71: case 72: D(2300, 1, .05f, note == 71 ? .12f : .4f, .5f, .25f);
	case 75: case 76: case 77: D(note == 77 ? 780 : note == 76 ? 1080 : 2100, 1, .03f, .05f, .5f, .6f);
	case 80: case 81: D(3700, 1, 0, note == 80 ? .07f : .8f, .5f, .25f);
	}
	v->drum = 1;
	v->step = d.hz / (float)s->rate;
	v->mstep = v->step * 1.47f;
	v->sweep = (float)pow(d.sweep, 48000.0 / s->rate);
	v->idx = d.hz > 300 ? .12f : .04f;
	v->idxrate = fall(.1f, s->rate);
	v->noise = d.noise * d.vol;
	v->tone = d.hz > 0 ? (1 - d.noise * .6f) * d.vol : 0;
	v->hp = d.hp;
	v->fb = 0;
	v->amp = 1;
	v->stage = 1;
	v->rate = v->dec = v->rel = fall(d.len * 2.2f, s->rate);
	v->target = 0;
}
static void note_on(struct synth *s, int ch, int note, int vel)
{
	struct voice *v = NULL;
	/* closed and pedal hi-hat end an open one */
	if (ch == 9 && (note == 42 || note == 44)) for (int i = 0; i < VOICES; i++) if (s->v[i].on && s->v[i].drum && s->v[i].note == 46) s->v[i].rate = fall(.05f, s->rate);
	for (int i = 0; i < VOICES && !v; i++) if (!s->v[i].on) v = &s->v[i];
	/* all taken: the quietest of those that are let go, or the oldest */
	if (!v) for (int i = 0; i < VOICES; i++) if (!v || (s->v[i].stage == 3) > (v->stage == 3) || ((s->v[i].stage == 3) == (v->stage == 3) && s->v[i].age - s->clock < v->age - s->clock)) v = &s->v[i];
	memset(v, 0, sizeof *v);
	v->on = 1;
	v->ch = (BYTE)ch;
	v->note = (BYTE)note;
	v->age = s->clock++;
	v->prog = s->c[ch].prog;
	v->vol = square(vel) * .85f + (float)vel / 127 * .15f;
	loud(s, v);
	if (ch == 9) { drum_on(s, v, note); return; }
	const struct patch *f = &family[v->prog >> 3];
	const float *k = kind[v->prog & 7];
	/* high notes are shorter and simpler, as strings are */
	float high = note > 60 ? 1 - (float)(note - 60) * .012f : 1 + (float)(60 - note) * .012f;
	v->tone = f->vol;
	v->idx = f->idx * k[1] * (.55f + .6f * v->vol) * (high > .3f ? high : .3f);
	v->idxrate = fall(f->idxt * high, s->rate);
	v->fb = f->fb;
	v->rate = 1 / (f->att * (float)s->rate + 1);
	v->dec = f->dec > 50 ? 1 : fall(f->dec * k[2] * high, s->rate);
	v->rel = fall(f->rel * 2, s->rate);
	v->target = f->sus;
	tune(s, v);
}
static void let_go(struct synth *s, struct voice *v) { UNUSED(s); if (v->drum) return; if (s->c[v->ch].sus >= 64) { v->held = 1; return; } v->stage = 3; v->rate = v->rel; }
static void control(struct synth *s, int ch, int c, int v)
{
	struct chan *k = &s->c[ch];
	BOOL level = FALSE;
	switch (c) {
	case 0: k->bankm = (BYTE)v; break;
	case 1: k->mod = (BYTE)v; break;
	case 6: if (!k->rpnh && !k->rpnl) { k->range = (BYTE)(v > 24 ? 24 : v); level = TRUE; } break;
	case 38: if (!k->rpnh && !k->rpnl) k->fine = (BYTE)v; break;
	case 7: k->vol = (BYTE)v; level = TRUE; break;
	case 10: k->pan = (BYTE)v; level = TRUE; break;
	case 11: k->expr = (BYTE)v; level = TRUE; break;
	case 64: k->sus = (BYTE)v; if (v < 64) for (int i = 0; i < VOICES; i++) if (s->v[i].on && s->v[i].ch == ch && s->v[i].held) { s->v[i].held = 0; let_go(s, &s->v[i]); } break;
	case 98: case 99: k->rpnl = k->rpnh = 127; break;
	case 100: k->rpnl = (BYTE)v; break;
	case 101: k->rpnh = (BYTE)v; break;
	case 120: for (int i = 0; i < VOICES; i++) if (s->v[i].on && s->v[i].ch == ch) { s->v[i].stage = 3; s->v[i].rate = fall(.02f, s->rate); } break;
	case 121: k->mod = 0; k->expr = 127; k->sus = 0; k->bend = 0; k->rpnl = k->rpnh = 127; level = TRUE; break;
	case 123: case 124: case 125: case 126: case 127: for (int i = 0; i < VOICES; i++) if (s->v[i].on && s->v[i].ch == ch) let_go(s, &s->v[i]); break;
	}
	if (level) for (int i = 0; i < VOICES; i++) if (s->v[i].on && s->v[i].ch == ch) { loud(s, &s->v[i]); tune(s, &s->v[i]); }
}
void synth_short(struct synth *s, DWORD m)
{
	int st = m & 0xf0, ch = m & 15, a = m >> 8 & 127, b = m >> 16 & 127;
	switch (st) {
	case 0x90: if (b) { note_on(s, ch, a, b); break; } __attribute__((fallthrough));
	case 0x80: for (int i = 0; i < VOICES; i++) if (s->v[i].on && s->v[i].ch == ch && s->v[i].note == a && s->v[i].stage != 3 && !s->v[i].held) let_go(s, &s->v[i]); break;
	case 0xb0: control(s, ch, a, b); break;
	case 0xc0: s->c[ch].prog = (BYTE)a; break;
	case 0xe0: s->c[ch].bend = (a | b << 7) - 8192; for (int i = 0; i < VOICES; i++) if (s->v[i].on && s->v[i].ch == ch) tune(s, &s->v[i]); break;
	}
}
void synth_sysex(struct synth *s, const BYTE *p, int n)
{
	if (n >= 6 && p[0] == 0xf0 && p[1] == 0x7e && p[3] == 9) synth_reset(s, TRUE);                                        /* GM on */
	else if (n >= 11 && p[1] == 0x41 && p[3] == 0x42 && p[4] == 0x12 && p[5] == 0x40 && !p[6] && p[7] == 0x7f) synth_reset(s, TRUE);   /* GS reset */
	else if (n >= 9 && p[1] == 0x43 && p[3] == 0x4c && !p[4] && !p[5] && p[6] == 0x7e) synth_reset(s, TRUE);               /* XG on */
	else if (n >= 8 && p[1] == 0x7f && p[3] == 4 && p[4] == 1) s->master = square(p[6] & 127);                             /* master volume */
}
void synth_mix(struct synth *s, float *o, int n, int ch)
{
	float lfo0 = s->lfo, lstep = 5.4f / (float)s->rate;
	for (int i = 0; i < VOICES; i++) {
		struct voice *v = &s->v[i];
		if (!v->on) continue;
		float l = v->l * v->vol * s->master, r = v->r * v->vol * s->master, lfo = lfo0, bend = (float)s->c[v->ch].mod / 127 * .012f, fb = 0;
		unsigned seed = s->seed + (unsigned)i * 7919;
		float low = v->mphase;                  /* a drum keeps its filter here */
		for (int k = 0; k < n; k++) {
			float x;
			if (v->drum) {
				x = 0;
				if (v->tone > 0) { v->phase += v->step; v->step *= v->sweep; if (v->phase > 1) v->phase -= 1; fb += v->mstep; if (fb > 1) fb -= 1; x = wav(v->phase + v->idx * wav(fb)) * v->tone; }
				if (v->noise > 0) { seed = seed * 1664525 + 1013904223; float w = (float)(int)seed / 2147483648.f; low += (w - low) * (1.02f - v->hp); x += (v->hp > .4f ? w - low * v->hp : low) * v->noise; }
				v->amp *= v->rate;
				if (v->amp < .0004f) { v->on = 0; break; }
			} else {
				float vib = 1;
				if (bend > 0) { lfo += lstep; vib += bend * wav(lfo); }
				v->phase += v->step * vib;
				v->mphase += v->mstep * vib;
				if (v->phase > 1) v->phase -= 1;
				if (v->mphase > 1) v->mphase -= (float)(int)v->mphase;
				float m = wav(v->mphase + v->sweep * v->fb);
				v->sweep = m;                   /* feedback of the modulator on itself */
				x = wav(v->phase + v->idx * m) * v->tone;
				v->idx *= v->idxrate;
				if (!v->stage) { v->amp += v->rate; if (v->amp >= 1) { v->amp = 1; v->stage = 1; } }
				else if (v->stage == 1) { v->amp = v->target + (v->amp - v->target) * v->dec; if (v->target == 0 && v->amp < .0004f) { v->on = 0; break; } }
				else { v->amp *= v->rate; if (v->amp < .0004f) { v->on = 0; break; } }
			}
			x *= v->amp;
			o[k * ch] += x * l;
			if (ch > 1) o[k * ch + 1] += x * r;
		}
		if (v->drum) { v->mphase = low; s->seed = seed; }
	}
	s->lfo = lfo0 + lstep * (float)n;
	if (s->lfo > 1) s->lfo -= (float)(int)s->lfo;
}
