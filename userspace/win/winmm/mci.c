/* SPDX-License-Identifier: EUPL-1.2 */
/* mci.c: "open x.wav alias a", "play a wait": commands for wave files and MIDI files */
#include "mm.h"
#include <digitalv.h>

__declspec(dllimport) int _vsnwprintf(WCHAR *, SIZE_T, const WCHAR *, va_list);         /* msvcrt */
static void wfmt(WCHAR *o, SIZE_T n, const WCHAR *f, ...) { va_list a; va_start(a, f); _vsnwprintf(o, n, f, a); va_end(a); o[n - 1] = 0; }

enum { WAV_DEV = 1, SEQ_DEV };
struct dev {
	MCIDEVICEID id; int kind; WCHAR alias[128], file[MAX_PATH];
	DWORD format;                           /* MCI_FORMAT_* */
	BYTE *data; const BYTE *pcm; SIZE_T len; WAVEFORMATEXTENSIBLE f;
	HWAVEOUT out; WAVEHDR h; SIZE_T from, to;
	HMIDISTRM seq; DWORD *ev; DWORD nev, div, length; MIDIHDR mh[32]; int nmh;
	HWND note; BOOL playing, paused;
	HANDLE done;
};
static struct dev *devs[32];
static CRITICAL_SECTION lock = { .DebugInfo = (void *)-1, .LockCount = -1 };
static struct dev *by_id(MCIDEVICEID id) { for (int i = 0; i < COUNT(devs); i++) if (devs[i] && devs[i]->id == id) return devs[i]; return NULL; }
static struct dev *by_name(const WCHAR *n) { for (int i = 0; i < COUNT(devs); i++) if (devs[i] && !_wcsicmp(devs[i]->alias, n)) return devs[i]; return NULL; }

/* ---- MIDI files: all tracks merged into events for a stream ----------------------------------------------------------------------------- */

static DWORD be(const BYTE *p, int n) { DWORD v = 0; while (n--) v = v << 8 | *p++; return v; }
struct track { const BYTE *p, *end; DWORD at; BYTE run; };
static DWORD varlen(struct track *t) { DWORD v = 0; for (int i = 0; i < 4 && t->p < t->end; i++) { BYTE b = *t->p++; v = v << 7 | (b & 127); if (!(b & 128)) break; } return v; }
static BOOL load_midi(struct dev *d, const BYTE *p, SIZE_T n)
{
	const BYTE *end = p + n;
	struct track t[64];
	int nt = 0;
	if (n > 20 && !memcmp(p, "RIFF", 4)) { p += 20; }
	if (end - p < 14 || memcmp(p, "MThd", 4)) return FALSE;
	int want = (int)be(p + 10, 2);
	d->div = be(p + 12, 2);
	p += 8 + be(p + 4, 4);
	while (nt < want && nt < COUNT(t) && end - p >= 8) {
		DWORD k = be(p + 4, 4);
		if (k > (SIZE_T)(end - p - 8)) k = (DWORD)(end - p - 8);
		if (!memcmp(p, "MTrk", 4)) { t[nt] = (struct track){ p + 8, p + 8 + k, 0, 0 }; t[nt].at = varlen(&t[nt]); nt++; }
		p += 8 + k;
	}
	DWORD cap = 0, now = 0, tempo = 500000;
	double ms = 0;
	for (;;) {
		struct track *k = NULL;
		for (int i = 0; i < nt; i++) if (t[i].p < t[i].end && (!k || t[i].at < k->at)) k = &t[i];
		if (!k) break;
		BYTE s = *k->p;
		if (s & 0x80) k->p++; else s = k->run;
		DWORD e = 0;
		BOOL keep = FALSE;
		if (s == 0xff && k->p < k->end) {
			BYTE type = *k->p++;
			DWORD l = varlen(k);
			if (l > (SIZE_T)(k->end - k->p)) l = (DWORD)(k->end - k->p);
			if (type == 0x51 && l == 3) { e = (DWORD)MEVT_TEMPO << 24 | be(k->p, 3); keep = TRUE; }
			k->p = type == 0x2f ? k->end : k->p + l;
		} else if (s == 0xf0 || s == 0xf7) { DWORD l = varlen(k); k->p += min(l, (SIZE_T)(k->end - k->p)); }
		else if (s >= 0x80) {
			int two = (s & 0xe0) != 0xc0;
			k->run = s;
			if (k->end - k->p < 1 + two) { k->p = k->end; continue; }
			e = s | (DWORD)k->p[0] << 8 | (two ? (DWORD)k->p[1] << 16 : 0);
			k->p += 1 + two;
			keep = TRUE;
		} else { k->p = k->end; continue; }
		DWORD when = k->at;
		if (keep) {
			if (d->nev == cap) { void *g = mem_grow(d->ev, (cap + 4096ull) * 12); if (!g) return FALSE; d->ev = g; cap += 4096; }
			ms += (double)(when - now) * (d->div ? tempo / 1000.0 / d->div : 1);
			d->ev[d->nev * 3] = when - now; d->ev[d->nev * 3 + 1] = 0; d->ev[d->nev * 3 + 2] = e;
			d->nev++;
			now = when;
			if (e >> 24 == MEVT_TEMPO) tempo = e & 0xffffff;
		}
		if (k->p < k->end) k->at += varlen(k);
	}
	d->length = (DWORD)ms;
	return d->nev > 0;
}

/* ---- a device ------------------------------------------------------------------------------------------------------------------------------- */

static void ended(struct dev *d, WPARAM how) { HWND w = d->note; d->note = NULL; d->playing = FALSE; SetEvent(d->done); if (w) PostMessageW(w, MM_MCINOTIFY, how, d->id); }
static void CALLBACK wave_told(HANDLE h, UINT m, DWORD_PTR i, DWORD_PTR a, DWORD_PTR b) { UNUSED(h); UNUSED(a); UNUSED(b); if (m == WOM_DONE && ((struct dev *)i)->playing) ended((struct dev *)i, MCI_NOTIFY_SUCCESSFUL); }
static void CALLBACK seq_told(HANDLE h, UINT m, DWORD_PTR i, DWORD_PTR a, DWORD_PTR b) { struct dev *d = (struct dev *)i; UNUSED(h); UNUSED(b); if (m == MOM_DONE && d->playing && (MIDIHDR *)a == &d->mh[d->nmh - 1]) ended(d, MCI_NOTIFY_SUCCESSFUL); }
static DWORD open_dev(struct dev *d)
{
	SIZE_T n;
	const WAVEFORMATEX *f;
	d->data = file_bytes(d->file, &n);
	if (!d->data) return MCIERR_FILE_NOT_FOUND;
	if (wave_parse(d->data, n, &f, &d->pcm, &d->len)) {
		d->kind = WAV_DEV;
		memcpy(&d->f, f, f->wFormatTag == WAVE_FORMAT_PCM ? 16 : min(sizeof d->f, sizeof *f + f->cbSize));
		return waveOutOpen(NULL, WAVE_MAPPER, &d->f.Format, 0, 0, WAVE_FORMAT_QUERY) ? MCIERR_WAVE_OUTPUTSUNSUITABLE : 0;
	}
	if (load_midi(d, d->data, n)) { d->kind = SEQ_DEV; return 0; }
	return MCIERR_INVALID_FILE;
}
static DWORD bytes_of(const struct dev *d, DWORD v) { return d->format == MCI_FORMAT_BYTES ? v : d->format == MCI_FORMAT_SAMPLES ? v * d->f.Format.nBlockAlign : (DWORD)((UINT64)v * d->f.Format.nAvgBytesPerSec / 1000 / d->f.Format.nBlockAlign * d->f.Format.nBlockAlign); }
static DWORD unit_of(const struct dev *d, UINT64 b) { return (DWORD)(d->format == MCI_FORMAT_BYTES ? b : d->format == MCI_FORMAT_SAMPLES ? b / d->f.Format.nBlockAlign : b * 1000 / d->f.Format.nAvgBytesPerSec); }
static void stop_dev(struct dev *d)
{
	if (d->playing) ended(d, MCI_NOTIFY_ABORTED);
	if (d->out) { MMTIME t = { .wType = TIME_BYTES }; waveOutGetPosition(d->out, &t, sizeof t); d->from = min(d->from + t.u.cb, d->len); waveOutReset(d->out); waveOutUnprepareHeader(d->out, &d->h, sizeof d->h); waveOutClose(d->out); d->out = NULL; }
	if (d->seq) { midiStreamStop(d->seq); for (int i = 0; i < d->nmh; i++) midiOutUnprepareHeader((HMIDIOUT)d->seq, &d->mh[i], sizeof d->mh[i]); midiStreamClose(d->seq); d->seq = NULL; }
	d->paused = FALSE;
}
static DWORD play_dev(struct dev *d, BOOL has_from, DWORD from, BOOL has_to, DWORD to, HWND note)
{
	if (d->paused && !has_from && !has_to) { d->paused = FALSE; if (d->out) waveOutRestart(d->out); if (d->seq) midiStreamRestart(d->seq); return 0; }
	stop_dev(d);
	ResetEvent(d->done);
	d->note = note;
	if (d->kind == WAV_DEV) {
		if (has_from) d->from = min(bytes_of(d, from), d->len); else if (d->from >= d->len) d->from = 0;
		d->to = has_to ? min(bytes_of(d, to), d->len) : d->len;
		if (waveOutOpen(&d->out, WAVE_MAPPER, &d->f.Format, (DWORD_PTR)wave_told, (DWORD_PTR)d, CALLBACK_FUNCTION)) return MCIERR_WAVE_OUTPUTSINUSE;
		d->h = (WAVEHDR){ .lpData = (LPSTR)d->pcm + d->from, .dwBufferLength = (DWORD)(d->to > d->from ? d->to - d->from : 0) };
		d->playing = TRUE;
		waveOutPrepareHeader(d->out, &d->h, sizeof d->h);
		waveOutWrite(d->out, &d->h, sizeof d->h);
		return 0;
	}
	UINT id = 0;
	if (midiStreamOpen(&d->seq, &id, 1, (DWORD_PTR)seq_told, (DWORD_PTR)d, CALLBACK_FUNCTION)) return MCIERR_SEQ_DIV_INCOMPATIBLE;
	DWORD p[2] = { 8, d->div }, per = (d->nev + COUNT(d->mh) - 1) / COUNT(d->mh);
	if (per < 1024) per = 1024;
	midiStreamProperty(d->seq, (LPBYTE)p, MIDIPROP_SET | MIDIPROP_TIMEDIV);
	d->nmh = 0;
	d->playing = TRUE;
	for (DWORD i = 0; i < d->nev; i += per) {
		MIDIHDR *h = &d->mh[d->nmh++];
		DWORD k = min(per, d->nev - i);
		*h = (MIDIHDR){ .lpData = (LPSTR)(d->ev + i * 3), .dwBufferLength = k * 12, .dwBytesRecorded = k * 12 };
		midiOutPrepareHeader((HMIDIOUT)d->seq, h, sizeof *h);
		midiStreamOut(d->seq, h, sizeof *h);
	}
	midiStreamRestart(d->seq);
	return 0;
}
static DWORD where(struct dev *d)
{
	if (d->kind == SEQ_DEV) { MMTIME t = { .wType = TIME_MS }; if (d->seq) midiStreamPosition(d->seq, &t, sizeof t); return d->seq ? t.u.ms : 0; }
	MMTIME t = { .wType = TIME_BYTES };
	if (d->out) waveOutGetPosition(d->out, &t, sizeof t); else t.u.cb = 0;
	return unit_of(d, d->from + t.u.cb);
}
static DWORD length(const struct dev *d) { return d->kind == SEQ_DEV ? d->length : unit_of(d, d->len); }
static void close_dev(struct dev *d)
{
	stop_dev(d);
	EnterCriticalSection(&lock);
	for (int i = 0; i < COUNT(devs); i++) if (devs[i] == d) devs[i] = NULL;
	LeaveCriticalSection(&lock);
	CloseHandle(d->done);
	mem_put(d->data);
	mem_put(d->ev);
	mem_put(d);
}
static struct dev *new_dev(const WCHAR *file, const WCHAR *alias, DWORD *e)
{
	static MCIDEVICEID next;
	struct dev *d = mem_get(sizeof *d);
	if (!d) { *e = MCIERR_OUT_OF_MEMORY; return NULL; }
	wcs_copy(d->file, file, MAX_PATH);
	wcs_copy(d->alias, alias && *alias ? alias : file, COUNT(d->alias));
	d->format = MCI_FORMAT_MILLISECONDS;
	d->done = CreateEventW(NULL, TRUE, TRUE, NULL);
	*e = open_dev(d);
	if (*e) { CloseHandle(d->done); mem_put(d->data); mem_put(d->ev); mem_put(d); return NULL; }
	EnterCriticalSection(&lock);
	int i = 0;
	while (i < COUNT(devs) && devs[i]) i++;
	if (i < COUNT(devs)) { devs[i] = d; if (!++next) next = 1; d->id = next; }
	LeaveCriticalSection(&lock);
	if (!d->id) { CloseHandle(d->done); mem_put(d->data); mem_put(d->ev); mem_put(d); *e = MCIERR_OUT_OF_MEMORY; return NULL; }
	return d;
}

/* ---- commands as text -------------------------------------------------------------------------------------------------------------------------- */

static const WCHAR *word(const WCHAR *s, WCHAR *o, int n)
{
	int k = 0;
	while (*s == ' ' || *s == '\t') s++;
	if (*s == '"') { for (s++; *s && *s != '"'; s++) if (k < n - 1) o[k++] = *s; if (*s) s++; }
	else for (; *s && *s != ' ' && *s != '\t'; s++) if (k < n - 1) o[k++] = *s;
	o[k] = 0;
	return s;
}
static DWORD number(const WCHAR *s) { DWORD v = 0; while (*s >= '0' && *s <= '9') v = v * 10 + (DWORD)(*s++ - '0'); return v; }
EXPORT MCIERROR WINAPI mciSendStringW(LPCWSTR s, LPWSTR out, UINT n, HWND w)
{
	WCHAR cmd[32], name[MAX_PATH], t[MAX_PATH], alias[128] = { 0 }, ans[200] = { 0 };
	DWORD e = 0, from = 0, to = 0;
	BOOL wait = FALSE, note = FALSE, hf = FALSE, ht = FALSE;
	struct dev *d;
	if (out && n) *out = 0;
	if (!s) return MCIERR_MISSING_COMMAND_STRING;
	s = word(s, cmd, COUNT(cmd));
	s = word(s, name, COUNT(name));
	if (!*cmd) return MCIERR_MISSING_COMMAND_STRING;
	if (!_wcsicmp(cmd, L"sysinfo")) { if (out && n) wcs_copy(out, L"2", n); return 0; }
	if (!*name) return MCIERR_MISSING_DEVICE_NAME;
	if (!_wcsicmp(cmd, L"open")) {
		while (*(s = word(s, t, COUNT(t))) || *t) { if (!_wcsicmp(t, L"alias")) s = word(s, alias, COUNT(alias)); else if (!_wcsicmp(t, L"type")) s = word(s, t, COUNT(t)); else if (!_wcsicmp(t, L"notify")) note = TRUE; if (!*s) break; }
		const WCHAR *f = name, *b = wcschr(name, '!');
		if (b) f = b + 1;
		if (by_name(*alias ? alias : f)) return MCIERR_DUPLICATE_ALIAS;
		if (!_wcsicmp(f, L"cdaudio")) return MCIERR_CANNOT_LOAD_DRIVER;
		d = new_dev(f, alias, &e);
		if (!d) return e;
		if (out && n) { wfmt(ans, COUNT(ans), L"%u", d->id); wcs_copy(out, ans, n); }
		if (note && w) PostMessageW(w, MM_MCINOTIFY, MCI_NOTIFY_SUCCESSFUL, d->id);
		return 0;
	}
	if (!_wcsicmp(name, L"all")) { for (int i = 0; i < COUNT(devs); i++) if ((d = devs[i])) { if (!_wcsicmp(cmd, L"close")) close_dev(d); else if (!_wcsicmp(cmd, L"stop")) stop_dev(d); } return 0; }
	d = by_name(name);
	if (!d) return MCIERR_INVALID_DEVICE_NAME;
	WCHAR w1[64] = { 0 }, w2[64] = { 0 }, w3[64] = { 0 };
	const WCHAR *q = word(s, w1, COUNT(w1));
	q = word(q, w2, COUNT(w2));
	word(q, w3, COUNT(w3));
	while (*s) {
		s = word(s, t, COUNT(t));
		if (!_wcsicmp(t, L"wait")) wait = TRUE;
		else if (!_wcsicmp(t, L"notify")) note = TRUE;
		else if (!_wcsicmp(t, L"from")) { s = word(s, t, COUNT(t)); from = number(t); hf = TRUE; }
		else if (!_wcsicmp(t, L"to")) { s = word(s, t, COUNT(t)); to = number(t); ht = TRUE; if (!_wcsicmp(t, L"start")) to = 0; if (!_wcsicmp(t, L"end")) to = length(d); }
	}
	if (!_wcsicmp(cmd, L"play")) { e = play_dev(d, hf, from, ht, to, note ? w : NULL); if (!e && wait) WaitForSingleObject(d->done, INFINITE); return e; }
	if (!_wcsicmp(cmd, L"stop")) { stop_dev(d); d->from = d->kind == WAV_DEV ? d->from : 0; }
	else if (!_wcsicmp(cmd, L"close")) { close_dev(d); return 0; }
	else if (!_wcsicmp(cmd, L"pause")) { if (d->playing) { d->paused = TRUE; if (d->out) waveOutPause(d->out); if (d->seq) midiStreamPause(d->seq); } }
	else if (!_wcsicmp(cmd, L"resume")) { if (d->paused) play_dev(d, FALSE, 0, FALSE, 0, d->note); }
	else if (!_wcsicmp(cmd, L"seek")) { stop_dev(d); if (d->kind == WAV_DEV) d->from = min(bytes_of(d, to), d->len); }
	else if (!_wcsicmp(cmd, L"set")) { if (!_wcsicmp(w1, L"time") && !_wcsicmp(w2, L"format")) d->format = !_wcsicmp(w3, L"bytes") ? MCI_FORMAT_BYTES : !_wcsicmp(w3, L"samples") ? MCI_FORMAT_SAMPLES : MCI_FORMAT_MILLISECONDS; }
	else if (!_wcsicmp(cmd, L"setaudio") || !_wcsicmp(cmd, L"cue") || !_wcsicmp(cmd, L"realize")) return 0;
	else if (!_wcsicmp(cmd, L"capability")) wcscpy(ans, !_wcsicmp(w1, L"device") ? d->kind == WAV_DEV ? L"waveaudio" : L"sequencer" : !_wcsicmp(w1, L"can") && (!_wcsicmp(w2, L"play")) ? L"true" : !_wcsicmp(w1, L"has") && !_wcsicmp(w2, L"audio") ? L"true" : L"false");
	else if (!_wcsicmp(cmd, L"info")) wcs_copy(ans, !_wcsicmp(w1, L"file") ? d->file : d->kind == WAV_DEV ? L"Sound" : L"MIDI Sequencer", COUNT(ans));
	else if (!_wcsicmp(cmd, L"status")) {
		if (!_wcsicmp(w1, L"mode")) wcscpy(ans, d->paused ? L"paused" : d->playing ? L"playing" : L"stopped");
		else if (!_wcsicmp(w1, L"position")) wfmt(ans, COUNT(ans), L"%u", where(d));
		else if (!_wcsicmp(w1, L"length")) wfmt(ans, COUNT(ans), L"%u", length(d));
		else if (!_wcsicmp(w1, L"ready")) wcscpy(ans, L"true");
		else if (!_wcsicmp(w1, L"time")) wcscpy(ans, d->format == MCI_FORMAT_BYTES ? L"bytes" : d->format == MCI_FORMAT_SAMPLES ? L"samples" : L"milliseconds");
		else if (!_wcsicmp(w1, L"number")) wcscpy(ans, L"1");
		else return MCIERR_BAD_CONSTANT;
	} else return MCIERR_UNRECOGNIZED_COMMAND;
	if (out && n) wcs_copy(out, ans, n);
	if (note && w) PostMessageW(w, MM_MCINOTIFY, MCI_NOTIFY_SUCCESSFUL, d->id);
	return 0;
}
EXPORT MCIERROR WINAPI mciSendStringA(LPCSTR s, LPSTR out, UINT n, HWND w)
{
	AUTOFREE WCHAR *c = s ? wide_of(CP_ACP, s, -1) : NULL;
	WCHAR t[512] = { 0 };
	MCIERROR e = mciSendStringW(c, t, COUNT(t), w);
	if (out && n) { WideCharToMultiByte(CP_ACP, 0, t, -1, out, (int)n, NULL, NULL); out[n - 1] = 0; }
	return e;
}

/* ---- the same as messages ------------------------------------------------------------------------------------------------------------------------- */

static DWORD command(MCIDEVICEID id, UINT m, DWORD_PTR f, DWORD_PTR p, BOOL wide)
{
	DWORD e = 0;
	if (m == MCI_OPEN) {
		MCI_OPEN_PARMSW *o = (MCI_OPEN_PARMSW *)p;
		if (!o) return MCIERR_NULL_PARAMETER_BLOCK;
		if (!(f & MCI_OPEN_ELEMENT)) return MCIERR_CANNOT_LOAD_DRIVER;
		AUTOFREE WCHAR *n = wide ? wcs_dup(o->lpstrElementName) : wide_of(CP_ACP, (const char *)o->lpstrElementName, -1), *a = !(f & MCI_OPEN_ALIAS) ? NULL : wide ? wcs_dup(o->lpstrAlias) : wide_of(CP_ACP, (const char *)o->lpstrAlias, -1);
		struct dev *d = n ? new_dev(n, a, &e) : NULL;
		if (d) { o->wDeviceID = d->id; if (f & MCI_NOTIFY) PostMessageW((HWND)o->dwCallback, MM_MCINOTIFY, MCI_NOTIFY_SUCCESSFUL, d->id); }
		return e;
	}
	if (id == MCI_ALL_DEVICE_ID) { for (int i = 0; i < COUNT(devs); i++) if (devs[i]) { if (m == MCI_CLOSE) close_dev(devs[i]); else if (m == MCI_STOP) stop_dev(devs[i]); } return 0; }
	struct dev *d = by_id(id);
	if (!d) return MCIERR_INVALID_DEVICE_ID;
	MCI_GENERIC_PARMS *g = (MCI_GENERIC_PARMS *)p;
	HWND w = f & MCI_NOTIFY && g ? (HWND)g->dwCallback : NULL;
	switch (m) {
	case MCI_PLAY: { const MCI_PLAY_PARMS *q = (const MCI_PLAY_PARMS *)p; e = play_dev(d, q && f & MCI_FROM, q ? q->dwFrom : 0, q && f & MCI_TO, q ? q->dwTo : 0, w); if (!e && f & MCI_WAIT) WaitForSingleObject(d->done, INFINITE); return e; }
	case MCI_STOP: stop_dev(d); break;
	case MCI_CLOSE: close_dev(d); if (w) PostMessageW(w, MM_MCINOTIFY, MCI_NOTIFY_SUCCESSFUL, id); return 0;
	case MCI_PAUSE: if (d->playing) { d->paused = TRUE; if (d->out) waveOutPause(d->out); if (d->seq) midiStreamPause(d->seq); } break;
	case MCI_RESUME: if (d->paused) play_dev(d, FALSE, 0, FALSE, 0, d->note); break;
	case MCI_SEEK: stop_dev(d); if (d->kind == WAV_DEV) { const MCI_SEEK_PARMS *q = (const MCI_SEEK_PARMS *)p; d->from = f & MCI_SEEK_TO_START ? 0 : f & MCI_SEEK_TO_END ? d->len : q ? min(bytes_of(d, q->dwTo), d->len) : 0; } break;
	case MCI_SET: if (f & MCI_SET_TIME_FORMAT && p) d->format = ((MCI_SET_PARMS *)p)->dwTimeFormat; break;
	case MCI_STATUS: {
		MCI_STATUS_PARMS *q = (MCI_STATUS_PARMS *)p;
		if (!q || !(f & MCI_STATUS_ITEM)) return MCIERR_MISSING_PARAMETER;
		switch (q->dwItem) {
		case MCI_STATUS_LENGTH: q->dwReturn = length(d); break;
		case MCI_STATUS_POSITION: q->dwReturn = f & MCI_STATUS_START ? 0 : where(d); break;
		case MCI_STATUS_NUMBER_OF_TRACKS: q->dwReturn = 1; break;
		case MCI_STATUS_MODE: q->dwReturn = d->paused ? MCI_MODE_PAUSE : d->playing ? MCI_MODE_PLAY : MCI_MODE_STOP; break;
		case MCI_STATUS_READY: case MCI_STATUS_MEDIA_PRESENT: q->dwReturn = TRUE; break;
		case MCI_STATUS_TIME_FORMAT: q->dwReturn = d->format; break;
		default: return MCIERR_UNSUPPORTED_FUNCTION;
		}
		break;
	}
	case MCI_GETDEVCAPS: { MCI_GETDEVCAPS_PARMS *q = (MCI_GETDEVCAPS_PARMS *)p; if (!q) return MCIERR_NULL_PARAMETER_BLOCK; q->dwReturn = q->dwItem == MCI_GETDEVCAPS_DEVICE_TYPE ? d->kind == WAV_DEV ? MCI_DEVTYPE_WAVEFORM_AUDIO : MCI_DEVTYPE_SEQUENCER : q->dwItem == MCI_GETDEVCAPS_CAN_PLAY || q->dwItem == MCI_GETDEVCAPS_HAS_AUDIO || q->dwItem == MCI_GETDEVCAPS_USES_FILES; break; }
	case MCI_CUE: case MCI_REALIZE: break;
	default: return MCIERR_UNSUPPORTED_FUNCTION;
	}
	if (w) PostMessageW(w, MM_MCINOTIFY, MCI_NOTIFY_SUCCESSFUL, id);
	return 0;
}
EXPORT MCIERROR WINAPI mciSendCommandW(MCIDEVICEID id, UINT m, DWORD_PTR f, DWORD_PTR p) { return command(id, m, f, p, TRUE); }
EXPORT MCIERROR WINAPI mciSendCommandA(MCIDEVICEID id, UINT m, DWORD_PTR f, DWORD_PTR p) { return command(id, m, f, p, FALSE); }
EXPORT MCIDEVICEID WINAPI mciGetDeviceIDW(LPCWSTR n) { const struct dev *d = n ? by_name(n) : NULL; return d ? d->id : 0; }
EXPORT MCIDEVICEID WINAPI mciGetDeviceIDA(LPCSTR n) { AUTOFREE WCHAR *w = n ? wide_of(CP_ACP, n, -1) : NULL; return mciGetDeviceIDW(w); }
EXPORT MCIDEVICEID WINAPI mciGetDeviceIDFromElementIDW(DWORD e, LPCWSTR t) { UNUSED(e); UNUSED(t); return 0; }
EXPORT MCIDEVICEID WINAPI mciGetDeviceIDFromElementIDA(DWORD e, LPCSTR t) { UNUSED(e); UNUSED(t); return 0; }
EXPORT WINBOOL WINAPI mciSetYieldProc(MCIDEVICEID id, YIELDPROC p, DWORD y) { UNUSED(p); UNUSED(y); return by_id(id) != NULL; }
EXPORT YIELDPROC WINAPI mciGetYieldProc(MCIDEVICEID id, LPDWORD y) { UNUSED(id); if (y) *y = 0; return NULL; }
EXPORT HTASK WINAPI mciGetCreatorTask(MCIDEVICEID id) { return by_id(id) ? (HTASK)(ULONG_PTR)GetCurrentThreadId() : NULL; }
EXPORT WINBOOL WINAPI mciExecute(LPCSTR s) { MCIERROR e = mciSendStringA(s, NULL, 0, NULL); if (e) { char t[160]; mciGetErrorStringA(e, t, sizeof t); MessageBoxA(NULL, t, s, MB_OK | MB_ICONERROR); } return !e; }
EXPORT WINBOOL WINAPI mciGetErrorStringW(MCIERROR e, LPWSTR t, UINT n)
{
	static const struct { DWORD e; const WCHAR *s; } m[] = { { 0, L"The specified command was carried out." }, { MCIERR_INVALID_DEVICE_ID, L"Invalid MCI device ID. Use the ID returned when opening the MCI device." }, { MCIERR_UNRECOGNIZED_COMMAND, L"The driver cannot recognize the specified command." }, { MCIERR_INVALID_DEVICE_NAME, L"The specified device is not open or is not recognized by MCI." },
		{ MCIERR_CANNOT_LOAD_DRIVER, L"The device driver cannot be loaded." }, { MCIERR_FILE_NOT_FOUND, L"Cannot find the specified file. Make sure the path and filename are correct." }, { MCIERR_INVALID_FILE, L"The specified file cannot be played on the specified MCI device." }, { MCIERR_DUPLICATE_ALIAS, L"The specified alias is already being used in this application. Use a unique alias." },
		{ MCIERR_OUT_OF_MEMORY, L"There is not enough memory for the requested operation." }, { MCIERR_MISSING_COMMAND_STRING, L"The command string is missing." }, { MCIERR_UNSUPPORTED_FUNCTION, L"The MCI device driver the system is using does not support the specified command." }, { MCIERR_WAVE_OUTPUTSINUSE, L"All wave devices that can play files in the current format are in use." } };
	for (int i = 0; i < COUNT(m); i++) if (m[i].e == e) { if (t) wcs_copy(t, m[i].s, n); return TRUE; }
	if (e < MCIERR_BASE || e > MCIERR_BASE + 400) return FALSE;
	if (t) wcs_copy(t, L"The command could not be carried out.", n);
	return TRUE;
}
EXPORT WINBOOL WINAPI mciGetErrorStringA(MCIERROR e, LPSTR t, UINT n) { WCHAR w[160]; if (!mciGetErrorStringW(e, w, COUNT(w))) return FALSE; if (t && n) { WideCharToMultiByte(CP_ACP, 0, w, -1, t, (int)n, NULL, NULL); t[n - 1] = 0; } return TRUE; }
