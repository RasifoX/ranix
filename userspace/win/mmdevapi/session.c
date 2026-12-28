/* SPDX-License-Identifier: EUPL-1.2 */
/* session.c: the streams of a program share a volume: sessions, the device's own volume, level meters */
#include "audio.h"

struct session {
	IAudioSessionControl2 c;
	ISimpleAudioVolume v;
	IChannelAudioVolume h;
	struct session *next;
	int dir;
	GUID id, group;
	float vol, ch[8];
	BOOL mute;
	WCHAR *name, *icon;
	IAudioSessionEvents *ev[8];
};
static struct session *all;
static CRITICAL_SECTION lock = { .DebugInfo = (void *)-1, .LockCount = -1 };
#define OF(t, field) ((struct session *)((char *)(t) - offsetof(struct session, field)))

float session_gain(const struct session *s, int ch) { return s->mute ? 0 : s->vol * s->ch[ch & 7]; }

FOREVER(sc_ref, IAudioSessionControl2)
FOREVER(sv_ref, ISimpleAudioVolume)
FOREVER(sh_ref, IChannelAudioVolume)
static HRESULT WINAPI sc_query(IAudioSessionControl2 *t, REFIID i, void **o) { if (!o) return E_POINTER; *o = NULL; return SAME(i, &IID_IUnknown) ? got(o, t) : session_get(OF(t, c), i, o); }
static HRESULT WINAPI sc_state(IAudioSessionControl2 *t, AudioSessionState *o) { if (!o) return E_POINTER; *o = session_streams(OF(t, c), TRUE) ? AudioSessionStateActive : session_streams(OF(t, c), FALSE) ? AudioSessionStateInactive : AudioSessionStateExpired; return S_OK; }
static HRESULT WINAPI sc_name(IAudioSessionControl2 *t, LPWSTR *o) { return text_out(o, OF(t, c)->name ? OF(t, c)->name : L""); }
static HRESULT WINAPI sc_setname(IAudioSessionControl2 *t, LPCWSTR s, LPCGUID g) { UNUSED(g); if (!s) return E_POINTER; WCHAR *n = wcs_dup(s), *o; if (!n) return E_OUTOFMEMORY; EnterCriticalSection(&lock); o = OF(t, c)->name; OF(t, c)->name = n; LeaveCriticalSection(&lock); mem_put(o); return S_OK; }
static HRESULT WINAPI sc_icon(IAudioSessionControl2 *t, LPWSTR *o) { return text_out(o, OF(t, c)->icon ? OF(t, c)->icon : L""); }
static HRESULT WINAPI sc_seticon(IAudioSessionControl2 *t, LPCWSTR s, LPCGUID g) { UNUSED(g); if (!s) return E_POINTER; WCHAR *n = wcs_dup(s), *o; if (!n) return E_OUTOFMEMORY; EnterCriticalSection(&lock); o = OF(t, c)->icon; OF(t, c)->icon = n; LeaveCriticalSection(&lock); mem_put(o); return S_OK; }
static HRESULT WINAPI sc_group(IAudioSessionControl2 *t, GUID *o) { if (!o) return E_POINTER; *o = OF(t, c)->group; return S_OK; }
static HRESULT WINAPI sc_setgroup(IAudioSessionControl2 *t, LPCGUID s, LPCGUID g) { UNUSED(g); if (!s) return E_POINTER; OF(t, c)->group = *s; return S_OK; }
static HRESULT WINAPI sc_listen(IAudioSessionControl2 *t, IAudioSessionEvents *e)
{
	HRESULT r = E_OUTOFMEMORY;
	if (!e) return E_POINTER;
	EnterCriticalSection(&lock);
	for (int i = 0; i < COUNT(OF(t, c)->ev); i++) if (!OF(t, c)->ev[i]) { OF(t, c)->ev[i] = e; IAudioSessionEvents_AddRef(e); r = S_OK; break; }
	LeaveCriticalSection(&lock);
	return r;
}
static HRESULT WINAPI sc_unlisten(IAudioSessionControl2 *t, IAudioSessionEvents *e)
{
	BOOL found = FALSE;
	if (!e) return E_POINTER;
	EnterCriticalSection(&lock);
	for (int i = 0; i < COUNT(OF(t, c)->ev) && !found; i++) if (OF(t, c)->ev[i] == e) { OF(t, c)->ev[i] = NULL; found = TRUE; }
	LeaveCriticalSection(&lock);
	if (found) IAudioSessionEvents_Release(e);
	return found ? S_OK : HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
}
static HRESULT WINAPI sc_id(IAudioSessionControl2 *t, LPWSTR *o)
{
	WCHAR s[MAX_PATH + 80] = L"{0.0.0.00000000}|";
	const GUID *g = &OF(t, c)->id;
	GetModuleFileNameW(NULL, s + wcslen(s), MAX_PATH);
	wcscat(s, L"%b");
	StringFromGUID2(g, s + wcslen(s), 40);
	return text_out(o, s);
}
static HRESULT WINAPI sc_pid(IAudioSessionControl2 *t, DWORD *o) { UNUSED(t); if (!o) return E_POINTER; *o = GetCurrentProcessId(); return S_OK; }
static HRESULT WINAPI sc_system(IAudioSessionControl2 *t) { UNUSED(t); return S_FALSE; }
static HRESULT WINAPI sc_duck(IAudioSessionControl2 *t, WINBOOL b) { UNUSED(t); UNUSED(b); return S_OK; }
static const IAudioSessionControl2Vtbl sc_table = { sc_query, sc_ref, sc_ref, sc_state, sc_name, sc_setname, sc_icon, sc_seticon, sc_group, sc_setgroup, sc_listen, sc_unlisten, sc_id, sc_id, sc_pid, sc_system, sc_duck };

static void tell(struct session *s, LPCGUID g)
{
	IAudioSessionEvents *e[COUNT(s->ev)];
	static const GUID none;
	clients_volume(s);
	EnterCriticalSection(&lock);
	for (int i = 0; i < COUNT(e); i++) if ((e[i] = s->ev[i])) IAudioSessionEvents_AddRef(e[i]);
	LeaveCriticalSection(&lock);
	for (int i = 0; i < COUNT(e); i++) if (e[i]) { IAudioSessionEvents_OnSimpleVolumeChanged(e[i], s->vol, s->mute, g ? g : &none); IAudioSessionEvents_Release(e[i]); }
}
static HRESULT WINAPI sv_query(ISimpleAudioVolume *t, REFIID i, void **o) { if (!o) return E_POINTER; *o = NULL; return SAME(i, &IID_IUnknown) ? got(o, t) : session_get(OF(t, v), i, o); }
static HRESULT WINAPI sv_set(ISimpleAudioVolume *t, float v, LPCGUID g) { if (!(v >= 0 && v <= 1)) return E_INVALIDARG; OF(t, v)->vol = v; tell(OF(t, v), g); return S_OK; }
static HRESULT WINAPI sv_get(ISimpleAudioVolume *t, float *v) { if (!v) return E_POINTER; *v = OF(t, v)->vol; return S_OK; }
static HRESULT WINAPI sv_mute(ISimpleAudioVolume *t, const WINBOOL m, LPCGUID g) { OF(t, v)->mute = m != 0; tell(OF(t, v), g); return S_OK; }
static HRESULT WINAPI sv_muted(ISimpleAudioVolume *t, WINBOOL *m) { if (!m) return E_POINTER; *m = OF(t, v)->mute; return S_OK; }
static const ISimpleAudioVolumeVtbl sv_table = { sv_query, sv_ref, sv_ref, sv_set, sv_get, sv_mute, sv_muted };

static UINT32 channels(int dir) { int c; SndRtxFormat(dir, NULL, &c, NULL); return (UINT32)c; }
static HRESULT WINAPI sh_query(IChannelAudioVolume *t, REFIID i, void **o) { if (!o) return E_POINTER; *o = NULL; return SAME(i, &IID_IUnknown) ? got(o, t) : session_get(OF(t, h), i, o); }
static HRESULT WINAPI sh_count(IChannelAudioVolume *t, UINT32 *n) { if (!n) return E_POINTER; *n = channels(OF(t, h)->dir); return S_OK; }
static HRESULT WINAPI sh_set(IChannelAudioVolume *t, UINT32 i, const float v, LPCGUID g) { UNUSED(g); if (i >= channels(OF(t, h)->dir) || !(v >= 0 && v <= 1)) return E_INVALIDARG; OF(t, h)->ch[i] = v; clients_volume(OF(t, h)); return S_OK; }
static HRESULT WINAPI sh_get(IChannelAudioVolume *t, UINT32 i, float *v) { if (!v) return E_POINTER; if (i >= channels(OF(t, h)->dir)) return E_INVALIDARG; *v = OF(t, h)->ch[i]; return S_OK; }
static HRESULT WINAPI sh_setall(IChannelAudioVolume *t, UINT32 n, const float *v, LPCGUID g) { UNUSED(g); if (!v) return E_POINTER; if (n != channels(OF(t, h)->dir)) return E_INVALIDARG; for (UINT32 i = 0; i < n; i++) if (!(v[i] >= 0 && v[i] <= 1)) return E_INVALIDARG; for (UINT32 i = 0; i < n; i++) OF(t, h)->ch[i] = v[i]; clients_volume(OF(t, h)); return S_OK; }
static HRESULT WINAPI sh_getall(IChannelAudioVolume *t, UINT32 n, float *v) { if (!v) return E_POINTER; if (n != channels(OF(t, h)->dir)) return E_INVALIDARG; for (UINT32 i = 0; i < n; i++) v[i] = OF(t, h)->ch[i]; return S_OK; }
static const IChannelAudioVolumeVtbl sh_table = { sh_query, sh_ref, sh_ref, sh_count, sh_set, sh_get, sh_setall, sh_getall };

struct session *session_of(int dir, LPCGUID g)
{
	static const GUID none;
	static struct session last[2];          /* when memory is out */
	if (!g) g = &none;
	EnterCriticalSection(&lock);
	struct session *s = all;
	while (s && (s->dir != dir || !SAME(&s->id, g))) s = s->next;
	if (!s) {
		s = mem_get(sizeof *s);
		if (!s) s = &last[dir];
		if (!s->c.lpVtbl) {
			s->c.lpVtbl = &sc_table;
			s->v.lpVtbl = &sv_table;
			s->h.lpVtbl = &sh_table;
			s->dir = dir;
			s->id = *g;
			s->vol = 1;
			for (int i = 0; i < 8; i++) s->ch[i] = 1;
			s->next = all;
			all = s;
		}
	}
	LeaveCriticalSection(&lock);
	return s;
}
HRESULT session_get(struct session *s, REFIID i, void **o)
{
	if (SAME(i, &IID_IAudioSessionControl) || SAME(i, &IID_IAudioSessionControl2)) return got(o, &s->c);
	if (SAME(i, &IID_ISimpleAudioVolume)) return got(o, &s->v);
	if (SAME(i, &IID_IChannelAudioVolume)) return got(o, &s->h);
	return E_NOINTERFACE;
}

/* ---- the manager ------------------------------------------------------------------------------------------------------------------------ */

struct walk { IAudioSessionEnumerator i; LONG refs; int n; struct session *s[]; };
static HRESULT WINAPI wa_query(IAudioSessionEnumerator *t, REFIID i, void **o) { *o = NULL; return SAME(i, &IID_IUnknown) || SAME(i, &IID_IAudioSessionEnumerator) ? got(o, t) : E_NOINTERFACE; }
static ULONG WINAPI wa_add(IAudioSessionEnumerator *t) { return (ULONG)InterlockedIncrement(&((struct walk *)t)->refs); }
static ULONG WINAPI wa_release(IAudioSessionEnumerator *t) { LONG n = InterlockedDecrement(&((struct walk *)t)->refs); if (!n) mem_put(t); return (ULONG)n; }
static HRESULT WINAPI wa_count(IAudioSessionEnumerator *t, int *n) { if (!n) return E_POINTER; *n = ((struct walk *)t)->n; return S_OK; }
static HRESULT WINAPI wa_get(IAudioSessionEnumerator *t, int i, IAudioSessionControl **o) { if (!o) return E_POINTER; *o = NULL; if (i < 0 || i >= ((struct walk *)t)->n) return E_INVALIDARG; return got((void **)o, &((struct walk *)t)->s[i]->c); }
static const IAudioSessionEnumeratorVtbl wa_table = { wa_query, wa_add, wa_release, wa_count, wa_get };

struct manager { IAudioSessionManager2 i; int dir; };
#define DIR(t) (((struct manager *)(t))->dir)
FOREVER(ma_ref, IAudioSessionManager2)
static HRESULT WINAPI ma_query(IAudioSessionManager2 *t, REFIID i, void **o) { if (!o) return E_POINTER; *o = NULL; return SAME(i, &IID_IUnknown) || SAME(i, &IID_IAudioSessionManager) || SAME(i, &IID_IAudioSessionManager2) ? got(o, t) : E_NOINTERFACE; }
static HRESULT WINAPI ma_control(IAudioSessionManager2 *t, LPCGUID g, DWORD f, IAudioSessionControl **o) { UNUSED(f); if (!o) return E_POINTER; return session_get(session_of(DIR(t), g), &IID_IAudioSessionControl, (void **)o); }
static HRESULT WINAPI ma_volume(IAudioSessionManager2 *t, LPCGUID g, DWORD f, ISimpleAudioVolume **o) { UNUSED(f); if (!o) return E_POINTER; return session_get(session_of(DIR(t), g), &IID_ISimpleAudioVolume, (void **)o); }
static HRESULT WINAPI ma_walk(IAudioSessionManager2 *t, IAudioSessionEnumerator **o)
{
	int n = 0;
	if (!o) return E_POINTER;
	*o = NULL;
	EnterCriticalSection(&lock);
	for (struct session *s = all; s; s = s->next) n += s->dir == DIR(t);
	struct walk *w = mem_get(sizeof *w + (SIZE_T)n * sizeof *w->s);
	if (w) { w->i.lpVtbl = &wa_table; w->refs = 1; for (struct session *s = all; s; s = s->next) if (s->dir == DIR(t)) w->s[w->n++] = s; *o = &w->i; }
	LeaveCriticalSection(&lock);
	return w ? S_OK : E_OUTOFMEMORY;
}
static HRESULT WINAPI ma_note(IAudioSessionManager2 *t, IAudioSessionNotification *n) { UNUSED(t); return n ? S_OK : E_POINTER; }
static HRESULT WINAPI ma_duck(IAudioSessionManager2 *t, LPCWSTR s, IAudioVolumeDuckNotification *n) { UNUSED(t); UNUSED(s); return n ? S_OK : E_POINTER; }
static HRESULT WINAPI ma_unduck(IAudioSessionManager2 *t, IAudioVolumeDuckNotification *n) { UNUSED(t); return n ? S_OK : E_POINTER; }
static const IAudioSessionManager2Vtbl ma_table = { ma_query, ma_ref, ma_ref, ma_control, ma_volume, ma_walk, ma_note, ma_note, ma_duck, ma_unduck };
static struct manager managers[2] = { { { &ma_table }, RXSND_OUT }, { { &ma_table }, RXSND_IN } };

/* ---- the device's volume: here it is the volume of this process's sum ------------------------------------------------------------------- */

static const GUID IID_meter = { 0xc02216f6, 0x8c67, 0x4b5b, { 0x9d, 0x00, 0xd0, 0x08, 0xe7, 0x3e, 0x00, 0x64 } };
struct volume { IAudioEndpointVolumeEx i; IAudioMeterInformation m; int dir; BOOL mute; float keep; IAudioEndpointVolumeCallback *cb[8]; };
#define VOL(t) ((struct volume *)(t))
#define VOLM(t) ((struct volume *)((char *)(t) - offsetof(struct volume, m)))
#define LOWEST (-65.25f)
__declspec(dllimport) double pow(double, double), log10(double);
FOREVER(ev_ref, IAudioEndpointVolumeEx)
FOREVER(me_ref, IAudioMeterInformation)
static float level(struct volume *v) { return v->mute ? v->keep : SndRtxMaster(v->dir, -1); }
static float to_db(float v) { double d = v <= 0 ? LOWEST : 20 * log10(v); return (float)(d < LOWEST ? LOWEST : d); }
static void changed(struct volume *v, LPCGUID g)
{
	AUDIO_VOLUME_NOTIFICATION_DATA d = { .bMuted = v->mute, .fMasterVolume = level(v), .nChannels = 1, .afChannelVolumes = { level(v) } };
	if (g) d.guidEventContext = *g;
	for (int i = 0; i < COUNT(v->cb); i++) if (v->cb[i]) v->cb[i]->lpVtbl->OnNotify(v->cb[i], &d);
}
static HRESULT WINAPI ev_query(IAudioEndpointVolumeEx *t, REFIID i, void **o) { if (!o) return E_POINTER; *o = NULL; return SAME(i, &IID_IUnknown) || SAME(i, &IID_IAudioEndpointVolume) || SAME(i, &IID_IAudioEndpointVolumeEx) ? got(o, t) : E_NOINTERFACE; }
static HRESULT WINAPI ev_listen(IAudioEndpointVolumeEx *t, IAudioEndpointVolumeCallback *c) { if (!c) return E_POINTER; for (int i = 0; i < COUNT(VOL(t)->cb); i++) if (!VOL(t)->cb[i]) { VOL(t)->cb[i] = c; c->lpVtbl->AddRef(c); return S_OK; } return E_OUTOFMEMORY; }
static HRESULT WINAPI ev_unlisten(IAudioEndpointVolumeEx *t, IAudioEndpointVolumeCallback *c) { if (!c) return E_POINTER; for (int i = 0; i < COUNT(VOL(t)->cb); i++) if (VOL(t)->cb[i] == c) { VOL(t)->cb[i] = NULL; c->lpVtbl->Release(c); return S_OK; } return S_OK; }
static HRESULT WINAPI ev_count(IAudioEndpointVolumeEx *t, UINT *n) { if (!n) return E_POINTER; *n = channels(VOL(t)->dir); return S_OK; }
static HRESULT WINAPI ev_set(IAudioEndpointVolumeEx *t, float v, LPCGUID g) { if (!(v >= 0 && v <= 1)) return E_INVALIDARG; if (VOL(t)->mute) VOL(t)->keep = v; else SndRtxMaster(VOL(t)->dir, v); changed(VOL(t), g); return S_OK; }
static HRESULT WINAPI ev_get(IAudioEndpointVolumeEx *t, float *v) { if (!v) return E_POINTER; *v = level(VOL(t)); return S_OK; }
static HRESULT WINAPI ev_setdb(IAudioEndpointVolumeEx *t, float d, LPCGUID g) { if (!(d >= LOWEST && d <= 0)) return E_INVALIDARG; return ev_set(t, (float)pow(10, d / 20.0), g); }
static HRESULT WINAPI ev_getdb(IAudioEndpointVolumeEx *t, float *v) { if (!v) return E_POINTER; *v = to_db(level(VOL(t))); return S_OK; }
static HRESULT WINAPI ev_csetdb(IAudioEndpointVolumeEx *t, UINT c, float d, LPCGUID g) { return c >= channels(VOL(t)->dir) ? E_INVALIDARG : ev_setdb(t, d, g); }
static HRESULT WINAPI ev_cset(IAudioEndpointVolumeEx *t, UINT c, float v, LPCGUID g) { return c >= channels(VOL(t)->dir) ? E_INVALIDARG : ev_set(t, v, g); }
static HRESULT WINAPI ev_cgetdb(IAudioEndpointVolumeEx *t, UINT c, float *v) { return c >= channels(VOL(t)->dir) ? E_INVALIDARG : ev_getdb(t, v); }
static HRESULT WINAPI ev_cget(IAudioEndpointVolumeEx *t, UINT c, float *v) { return c >= channels(VOL(t)->dir) ? E_INVALIDARG : ev_get(t, v); }
static HRESULT WINAPI ev_mute(IAudioEndpointVolumeEx *t, WINBOOL m, LPCGUID g) { struct volume *v = VOL(t); if (!v->mute == !m) return S_FALSE; if (m) { v->keep = SndRtxMaster(v->dir, -1); v->mute = TRUE; SndRtxMaster(v->dir, 0); } else { v->mute = FALSE; SndRtxMaster(v->dir, v->keep); } changed(v, g); return S_OK; }
static HRESULT WINAPI ev_muted(IAudioEndpointVolumeEx *t, WINBOOL *m) { if (!m) return E_POINTER; *m = VOL(t)->mute; return S_OK; }
static HRESULT WINAPI ev_step(IAudioEndpointVolumeEx *t, UINT *s, UINT *n) { if (!s || !n) return E_POINTER; *n = 51; *s = (UINT)(level(VOL(t)) * 50 + .5f); return S_OK; }
static HRESULT WINAPI ev_up(IAudioEndpointVolumeEx *t, LPCGUID g) { float v = level(VOL(t)) + .02f; return ev_set(t, v > 1 ? 1 : v, g); }
static HRESULT WINAPI ev_down(IAudioEndpointVolumeEx *t, LPCGUID g) { float v = level(VOL(t)) - .02f; return ev_set(t, v < 0 ? 0 : v, g); }
static HRESULT WINAPI ev_hard(IAudioEndpointVolumeEx *t, DWORD *m) { UNUSED(t); if (!m) return E_POINTER; *m = 0; return S_OK; }
static HRESULT WINAPI ev_range(IAudioEndpointVolumeEx *t, float *a, float *b, float *c) { UNUSED(t); if (!a || !b || !c) return E_POINTER; *a = LOWEST; *b = 0; *c = .03125f; return S_OK; }
static HRESULT WINAPI ev_crange(IAudioEndpointVolumeEx *t, UINT i, float *a, float *b, float *c) { return i >= channels(VOL(t)->dir) ? E_INVALIDARG : ev_range(t, a, b, c); }
static const IAudioEndpointVolumeExVtbl ev_table = { ev_query, ev_ref, ev_ref, ev_listen, ev_unlisten, ev_count, ev_setdb, ev_set, ev_getdb, ev_get, ev_csetdb, ev_cset, ev_cgetdb, ev_cget, ev_mute, ev_muted, ev_step, ev_up, ev_down, ev_hard, ev_range, ev_crange };

static HRESULT WINAPI me_query(IAudioMeterInformation *t, REFIID i, void **o) { if (!o) return E_POINTER; *o = NULL; return SAME(i, &IID_IUnknown) || SAME(i, &IID_meter) ? got(o, t) : E_NOINTERFACE; }
static HRESULT WINAPI me_peak(IAudioMeterInformation *t, float *v) { if (!v) return E_POINTER; *v = SndRtxPeak(VOLM(t)->dir); return S_OK; }
static HRESULT WINAPI me_count(IAudioMeterInformation *t, UINT *n) { if (!n) return E_POINTER; *n = channels(VOLM(t)->dir); return S_OK; }
static HRESULT WINAPI me_peaks(IAudioMeterInformation *t, UINT32 n, float *v) { if (!v) return E_POINTER; if (n != channels(VOLM(t)->dir)) return E_INVALIDARG; for (UINT32 i = 0; i < n; i++) v[i] = SndRtxPeak(VOLM(t)->dir); return S_OK; }
static HRESULT WINAPI me_hard(IAudioMeterInformation *t, DWORD *m) { UNUSED(t); if (!m) return E_POINTER; *m = 0; return S_OK; }
static const IAudioMeterInformationVtbl me_table = { me_query, me_ref, me_ref, me_peak, me_count, me_peaks, me_hard };
static struct volume volumes[2] = { { { &ev_table }, { &me_table }, RXSND_OUT, FALSE, 1, { 0 } }, { { &ev_table }, { &me_table }, RXSND_IN, FALSE, 1, { 0 } } };

HRESULT manager_get(int dir, REFIID i, void **o)
{
	if (SAME(i, &IID_IAudioSessionManager) || SAME(i, &IID_IAudioSessionManager2)) return got(o, &managers[dir].i);
	if (SAME(i, &IID_IAudioEndpointVolume) || SAME(i, &IID_IAudioEndpointVolumeEx)) return got(o, &volumes[dir].i);
	if (SAME(i, &IID_meter)) return got(o, &volumes[dir].m);
	return E_NOINTERFACE;
}
