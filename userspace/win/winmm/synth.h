/* SPDX-License-Identifier: EUPL-1.2 */
/* synth.h: a small General MIDI synthesizer, two sine operators for each voice */
#ifndef RANIX_WIN_SYNTH_H
#define RANIX_WIN_SYNTH_H
enum { VOICES = 64 };
struct voice { BYTE on, ch, note, held, drum; unsigned age; float phase, mphase, step, mstep, vol, l, r, amp, target, rate, idx, idxrate, sweep, fb, noise, tone, hp, dec, rel; int stage; short prog; };
struct chan { BYTE prog, vol, expr, pan, mod, sus, rpnl, rpnh, bankm, range, fine; int bend; };
struct synth { struct voice v[VOICES]; struct chan c[16]; unsigned clock, seed; float master, lfo; int rate; };
void synth_reset(struct synth *, BOOL all);
/* a message as midiOutShortMsg takes it */
void synth_short(struct synth *, DWORD m);
void synth_sysex(struct synth *, const BYTE *p, int n);
/* adds n frames of ch floats */
void synth_mix(struct synth *, float *o, int n, int ch);
#endif
