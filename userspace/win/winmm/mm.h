/* SPDX-License-Identifier: EUPL-1.2 */
/* mm.h: what the files of winmm.dll share */
#ifndef RANIX_WIN_MM_H
#define RANIX_WIN_MM_H
#define _WINMM_
#include <stdarg.h>
#include "nt.h"
#include <mmsystem.h>
#include <mmreg.h>
#include "guidll.h"
#include "sndcore.h"
enum { DOUT, DIN };

/* a callback as waveOutOpen and the MIDI functions take it */
struct call { DWORD kind; DWORD_PTR fn, inst; };
/* tells the program; a function is called by our own thread, never by the sound thread */
void call_program(const struct call *, HANDLE h, UINT msg, DWORD_PTR a, DWORD_PTR b);
/* waits until everything told so far has arrived, but not for ever */
void call_wait(void);
BOOL call_ok(DWORD_PTR fn, DWORD flags);

/* mmdevapi.dll, loaded when the first sound is wanted; FALSE = not there */
struct snd {
	BOOL (WINAPI *there)(int); BOOL (WINAPI *name)(int, WCHAR *, int); void (WINAPI *format)(int, int *, int *, int *); void (WINAPI *lock)(int, BOOL); BOOL (WINAPI *start)(int, SNDSRC *); void (WINAPI *stop)(int, SNDSRC *);
	LONG64 (WINAPI *mixed)(int); double (WINAPI *heard)(int);
	BOOL (WINAPI *copen)(SNDCONV *, const WAVEFORMATEX *, int); void (WINAPI *cclose)(SNDCONV *); void (WINAPI *creset)(SNDCONV *); int (WINAPI *cneed)(SNDCONV *, int); int (WINAPI *cmix)(SNDCONV *, const void *, int, float *, int); int (WINAPI *ctake)(SNDCONV *, const float *, int, void *, int);
};
extern struct snd snd;
BOOL snd_ready(void);

/* a whole WAVE file in memory: its format and its samples */
BOOL wave_parse(const BYTE *p, SIZE_T n, const WAVEFORMATEX **f, const BYTE **data, SIZE_T *len);
BYTE *file_bytes(const WCHAR *name, SIZE_T *n);
MMRESULT error_text(MMRESULT e, WCHAR *t, UINT n, UINT kind);  /* kind 0 = wave, 1 = midi */
extern HINSTANCE self;
#endif
