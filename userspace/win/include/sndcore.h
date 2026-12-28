/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * sndcore.h: the one place where sound of this process is mixed (mmdevapi.dll),
 * for WASAPI, winmm and DirectSound. A period of 10 ms at a time: the sound
 * thread waits until the device has room, asks every source for its share and
 * writes the sum. After guidll.h; needs mmreg.h.
 */
#ifndef RANIX_WIN_SNDCORE_H
#define RANIX_WIN_SNDCORE_H

typedef struct sndsrc SNDSRC;
struct sndsrc {
	SNDSRC *next;
	/*
	 * playing: adds its sound to p. Recording: takes what is in p. In the
	 * sound thread with the engine's lock held, frames of ch floats.
	 */
	void (*period)(SNDSRC *, float *p, int frames, int ch, int rate);
	int on;                                 /* counted as running; only the engine changes it */
	int late;                               /* comes after all others: hears the sum (loopback) */
};

/* a program's format into floats of the engine and back, with any rate */
typedef struct {
	int kind, bytes, ch, rate;              /* of the program's side; bytes = one frame */
	DWORD mask;
	int och, orate;                         /* of the engine's side */
	float map[8][8];                        /* [program's channel][engine's channel] */
	float gain[8];                          /* of the program's channels, may change any time */
	double step, at;                        /* program's frames per engine's frame; place in hist */
	int taps;
	float *win, *hist;                      /* filter; frames waiting, och floats each */
	int have, room;
} SNDCONV;
enum { SND_U8, SND_S16, SND_S24, SND_S32, SND_F32, SND_F64, SND_ALAW, SND_MULAW, SND_S24IN32 };

#ifndef SNDCORE_SELF
#define SNDIMP __declspec(dllimport)
#else
#define SNDIMP __declspec(dllexport)
#endif
SNDIMP BOOL WINAPI SndRtxThere(int dir);
SNDIMP BOOL WINAPI SndRtxName(int dir, WCHAR *out, int n);
SNDIMP void WINAPI SndRtxFormat(int dir, int *rate, int *channels, int *period);
SNDIMP void WINAPI SndRtxLock(int dir, BOOL on);
/* adds a source, or starts one again; the device opens when the first one runs. FALSE = no device */
SNDIMP BOOL WINAPI SndRtxStart(int dir, SNDSRC *);
/* when it has returned nobody uses the source any more */
SNDIMP void WINAPI SndRtxStop(int dir, SNDSRC *);
/* frames mixed since the start, the present period included, and frames the speaker has played of them; with the lock held */
SNDIMP LONG64 WINAPI SndRtxMixed(int dir);
SNDIMP double WINAPI SndRtxHeard(int dir);
SNDIMP float WINAPI SndRtxMaster(int dir, float v);        /* < 0 = only ask */
/* loudest sample of the last period, for level meters */
SNDIMP float WINAPI SndRtxPeak(int dir);

/* in: TRUE for recording (engine to program). FALSE = a format we do not know */
SNDIMP BOOL WINAPI SndRtxConvOpen(SNDCONV *, const WAVEFORMATEX *, int dir);
SNDIMP void WINAPI SndRtxConvClose(SNDCONV *);
SNDIMP void WINAPI SndRtxConvReset(SNDCONV *);
/* how many of the program's frames the next n frames of the engine take */
SNDIMP int WINAPI SndRtxConvNeed(SNDCONV *, int n);
/* mixes up to n frames out of k of the program's; returns frames made. Everything of in is taken. */
SNDIMP int WINAPI SndRtxConvMix(SNDCONV *, const void *in, int k, float *mix, int n);
/* recording: at most room frames for the program out of n of the engine's */
SNDIMP int WINAPI SndRtxConvTake(SNDCONV *, const float *in, int n, void *out, int room);
#endif
