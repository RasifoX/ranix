/* SPDX-License-Identifier: EUPL-1.2 */
/* play.c: PlaySound: one sound of the system at a time */
#include "mm.h"

__declspec(dllimport) double sin(double), exp(double);            /* msvcrt */
struct sound { SNDSRC src; SNDCONV conv; const BYTE *data; SIZE_T len, at; int bytes, tail; BOOL loop; HANDLE done; void *own; };
#define S(s) ((struct sound *)(s))
static CRITICAL_SECTION lock = { .DebugInfo = (void *)-1, .LockCount = -1 };
static struct sound *now;                       /* what plays; ended ones are taken away by the next call */

static void part(SNDSRC *q, float *mix, int n, int ch, int rate)
{
	struct sound *s = S(q);
	int done = 0;
	UNUSED(rate);
	while (done < n) {
		int need = snd.cneed(&s->conv, n - done), k = (int)min((SIZE_T)need, (s->len - s->at) / (SIZE_T)s->bytes);
		if (!k && need) { if (s->loop && s->len >= (SIZE_T)s->bytes) { s->at = 0; continue; } break; }
		done += snd.cmix(&s->conv, s->data + s->at, k, mix + done * ch, n - done);
		s->at += (SIZE_T)k * (SIZE_T)s->bytes;
	}
	/* until it has left the speaker */
	if (done < n && ++s->tail == 6) SetEvent(s->done);
}
static void drop(struct sound *s)
{
	if (!s) return;
	snd.stop(DOUT, &s->src);
	snd.cclose(&s->conv);
	SetEvent(s->done);
	CloseHandle(s->done);
	mem_put(s->own);
	mem_put(s);
}
/* the sound of the system: a small bell. 22050 Hz, one channel */
static const BYTE *bell(SIZE_T *n)
{
	static short b[44 / 2 + 11025];
	static LONG made;
	const int len = 11025;
	if (!made) {
		DWORD head[11] = { 0x46464952, 36 + (DWORD)len * 2, 0x45564157, 0x20746d66, 16, 1 | 1 << 16, 22050, 44100, 2 | 16 << 16, 0x61746164, (DWORD)len * 2 };
		memcpy(b, head, 44);
		for (int i = 0; i < len; i++) {
			double t = i / 22050., a = i < 60 ? i / 60. : 1, u = t - .09, v = sin(6.2831853 * 659.26 * t) * exp(-t * 9);
			if (u > 0) v = v * .6 + sin(6.2831853 * 523.25 * u) * exp(-u * 8) * (u < .003 ? u / .003 : 1);
			b[22 + i] = (short)(v * a * 7000);
		}
		InterlockedExchange(&made, 1);
	}
	*n = 44 + (SIZE_T)len * 2;
	return (const BYTE *)b;
}
static BOOL play(const void *what, HMODULE m, DWORD f, BOOL ansi)
{
	void *own = NULL;
	const BYTE *p = NULL, *data;
	SIZE_T n = 0, len;
	const WAVEFORMATEX *fmt;
	AUTOFREE WCHAR *conv = NULL;
	const WCHAR *name = what;
	/* SND_RESOURCE has the bit of SND_MEMORY in it */
	BOOL res = (f & SND_RESOURCE) == SND_RESOURCE, mem = !res && f & SND_MEMORY;
	if (!snd_ready()) return FALSE;
	if (what && !mem && !IS_INTRESOURCE(what) && ansi) name = conv = wide_of(CP_ACP, what, -1);
	if (f & SND_NOSTOP) { EnterCriticalSection(&lock); BOOL busy = now && WaitForSingleObject(now->done, 0) != WAIT_OBJECT_0; LeaveCriticalSection(&lock); if (busy) return FALSE; }
	if (!what || f & SND_PURGE) { EnterCriticalSection(&lock); struct sound *o = now; now = NULL; drop(o); LeaveCriticalSection(&lock); return TRUE; }

	if (mem) { DWORD k; p = what; if (memcmp(p, "RIFF", 4)) return FALSE; memcpy(&k, p + 4, 4); n = (SIZE_T)k + 8; }
	else if (res) { HRSRC r = FindResourceW(m, name, L"WAVE"); if (!r) r = FindResourceW(m, name, L"SOUND"); if (r) { p = LockResource(LoadResource(m, r)); n = SizeofResource(m, r); } }
	else {
		BOOL alias = (f & SND_ALIAS_ID) == SND_ALIAS_ID || IS_INTRESOURCE(what);
		if (!alias && !(f & SND_ALIAS)) {
			WCHAR path[MAX_PATH], *part;
			p = own = file_bytes(name, &n);
			if (!p && (SearchPathW(NULL, name, L".wav", MAX_PATH, path, &part) || SearchPathW(L"C:\\windows\\Media", name, L".wav", MAX_PATH, path, &part))) p = own = file_bytes(path, &n);
			if (!p && f & SND_FILENAME && f & SND_NODEFAULT) return FALSE;
			if (!p && !(f & SND_FILENAME)) alias = TRUE;
		} else alias = TRUE;
		/* names of system sounds all give the same bell */
		static const WCHAR *const known[] = { L".Default", L"System", L"SystemAsterisk", L"SystemDefault", L"SystemExclamation", L"SystemExit", L"SystemHand", L"SystemQuestion", L"SystemStart", L"SystemWelcome", L"MailBeep", L"MenuCommand", L"MenuPopup" };
		BOOL ok = IS_INTRESOURCE(what);
		for (int i = 0; i < COUNT(known) && !ok && alias; i++) ok = !_wcsicmp(name, known[i]);
		if (!p && !ok && f & SND_NODEFAULT) return FALSE;
	}
	if (!p) p = bell(&n);
	if (!wave_parse(p, n, &fmt, &data, &len)) { mem_put(own); if (f & SND_NODEFAULT) return FALSE; own = NULL; p = bell(&n); wave_parse(p, n, &fmt, &data, &len); }
	WAVEFORMATEXTENSIBLE x = { 0 };
	memcpy(&x, fmt, fmt->wFormatTag == WAVE_FORMAT_PCM ? 16 : min(sizeof x, sizeof *fmt + fmt->cbSize));
	struct sound *s = mem_get(sizeof *s);
	if (!s || !snd.copen(&s->conv, &x.Format, DOUT)) { mem_put(own); mem_put(s); return FALSE; }
	s->own = own;
	s->data = data;
	s->len = len;
	s->bytes = x.Format.nBlockAlign;
	s->loop = (f & SND_LOOP) && (f & SND_ASYNC);
	s->src.period = part;
	s->done = CreateEventW(NULL, TRUE, FALSE, NULL);
	HANDLE wait = NULL;
	if (!(f & SND_ASYNC)) DuplicateHandle(GetCurrentProcess(), s->done, GetCurrentProcess(), &wait, 0, FALSE, DUPLICATE_SAME_ACCESS);
	EnterCriticalSection(&lock);
	struct sound *o = now;
	now = s;
	drop(o);
	BOOL ok = snd.there(DOUT) && snd.start(DOUT, &s->src);
	if (!ok) { now = NULL; drop(s); }
	LeaveCriticalSection(&lock);
	if (wait) { if (ok) WaitForSingleObject(wait, INFINITE); CloseHandle(wait); }
	return ok;
}
EXPORT WINBOOL WINAPI PlaySoundW(LPCWSTR s, HMODULE m, DWORD f) { return play(s, m, f, FALSE); }
EXPORT WINBOOL WINAPI PlaySoundA(LPCSTR s, HMODULE m, DWORD f) { return play(s, m, f, TRUE); }
EXPORT WINBOOL WINAPI sndPlaySoundW(LPCWSTR s, UINT f) { return play(s, NULL, f & (SND_ASYNC | SND_LOOP | SND_MEMORY | SND_NODEFAULT | SND_NOSTOP), FALSE); }
EXPORT WINBOOL WINAPI sndPlaySoundA(LPCSTR s, UINT f) { return play(s, NULL, f & (SND_ASYNC | SND_LOOP | SND_MEMORY | SND_NODEFAULT | SND_NOSTOP), TRUE); }
