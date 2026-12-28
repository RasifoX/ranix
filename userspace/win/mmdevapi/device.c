/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * device.c: which sound devices there are. One to play and one to record: the
 * desktop's default. Which card that is, the user chooses in the desktop's
 * own settings, for every program in the same way.
 */
#include "audio.h"
#include <propsys.h>
#include <propvarutil.h>
#define INITGUID
#include <propkeydef.h>

static const WCHAR *const ids[2] = { L"{0.0.0.00000000}.{5f1b8d3a-6c44-4f0e-9a51-7261736f0001}", L"{0.0.1.00000000}.{5f1b8d3a-6c44-4f0e-9a51-7261736f0002}" };
static const WCHAR *const guids[2] = { L"{5F1B8D3A-6C44-4F0E-9A51-7261736F0001}", L"{5F1B8D3A-6C44-4F0E-9A51-7261736F0002}" };
struct device { IMMDevice d; IMMEndpoint e; IPropertyStore p; int dir; };
#define DEVD(t) ((struct device *)(t))
#define DEVE(t) ((struct device *)((char *)(t) - offsetof(struct device, e)))
#define DEVP(t) ((struct device *)((char *)(t) - offsetof(struct device, p)))
FOREVER(de_ref, IMMDevice)
FOREVER(ep_ref, IMMEndpoint)
FOREVER(pr_ref, IPropertyStore)

/* ---- what is known about a device ------------------------------------------------------------------------------------------ */

static const PROPERTYKEY keys[] = {
	{ { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } }, 14 },     /* the name for people */
	{ { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } }, 2 },      /* what it is */
	{ { 0x026e516e, 0xb814, 0x414b, { 0x83, 0xcd, 0x85, 0x6d, 0x6f, 0xef, 0x48, 0x22 } }, 2 },      /* the card */
	{ { 0x1da5d803, 0xd492, 0x4edd, { 0x8c, 0x23, 0xe0, 0xc0, 0xff, 0xee, 0x7f, 0x0e } }, 0 },      /* form: speakers, microphone */
	{ { 0x1da5d803, 0xd492, 0x4edd, { 0x8c, 0x23, 0xe0, 0xc0, 0xff, 0xee, 0x7f, 0x0e } }, 4 },      /* its GUID, as DirectSound uses it */
	{ { 0x1da5d803, 0xd492, 0x4edd, { 0x8c, 0x23, 0xe0, 0xc0, 0xff, 0xee, 0x7f, 0x0e } }, 3 },      /* speakers */
	{ { 0xf19f064d, 0x082c, 0x4e27, { 0xbc, 0x73, 0x68, 0x82, 0xa1, 0xbb, 0x8e, 0x4c } }, 0 },      /* format */
};
static HRESULT WINAPI pr_query(IPropertyStore *t, REFIID i, void **o) { if (!o) return E_POINTER; *o = NULL; return SAME(i, &IID_IUnknown) || SAME(i, &IID_IPropertyStore) ? got(o, t) : E_NOINTERFACE; }
static HRESULT WINAPI pr_count(IPropertyStore *t, DWORD *n) { UNUSED(t); if (!n) return E_POINTER; *n = COUNT(keys); return S_OK; }
static HRESULT WINAPI pr_at(IPropertyStore *t, DWORD i, PROPERTYKEY *k) { UNUSED(t); if (!k) return E_POINTER; if (i >= COUNT(keys)) return E_INVALIDARG; *k = keys[i]; return S_OK; }
static HRESULT WINAPI pr_get(IPropertyStore *t, REFPROPERTYKEY k, PROPVARIANT *v)
{
	int dir = DEVP(t)->dir, i = 0;
	WCHAR n[200];
	if (!k || !v) return E_POINTER;
	memset(v, 0, sizeof *v);
	while (i < COUNT(keys) && memcmp(&keys[i], k, sizeof *k)) i++;
	switch (i) {
	case 0: if (!SndRtxName(dir, n, COUNT(n)) && !*n) wcscpy(n, dir ? L"Microphone" : L"Speakers"); break;
	case 1: wcscpy(n, dir ? L"Microphone" : L"Speakers"); break;
	case 2: { WCHAR b[200], *p; wcscpy(n, L"Default sound device"); if (SndRtxName(dir, b, COUNT(b)) && (p = wcschr(b, '('))) { wcscpy(n, p + 1); if ((p = wcsrchr(n, ')'))) *p = 0; } break; }
	case 3: v->vt = VT_UI4; v->ulVal = dir ? 4 : 1; return S_OK;
	case 4: wcscpy(n, guids[dir]); break;
	case 5: v->vt = VT_UI4; v->ulVal = KSAUDIO_SPEAKER_STEREO; return S_OK;
	case 6: {
		/* the device itself: 16 bits, what it is set to in a control panel */
		WAVEFORMATEXTENSIBLE x;
		mix_format(dir, &x);
		x.Format.wBitsPerSample = 16;
		x.Format.nBlockAlign = (WORD)(x.Format.nChannels * 2);
		x.Format.nAvgBytesPerSec = x.Format.nSamplesPerSec * x.Format.nBlockAlign;
		x.Samples.wValidBitsPerSample = 16;
		x.SubFormat.Data1 = WAVE_FORMAT_PCM;
		if (!(v->blob.pBlobData = CoTaskMemAlloc(sizeof x))) return E_OUTOFMEMORY;
		memcpy(v->blob.pBlobData, &x, sizeof x);
		v->blob.cbSize = sizeof x;
		v->vt = VT_BLOB;
		return S_OK;
	}
	default: return S_OK;                   /* VT_EMPTY: not known */
	}
	v->vt = VT_LPWSTR;
	return text_out(&v->pwszVal, n);
}
static HRESULT WINAPI pr_set(IPropertyStore *t, REFPROPERTYKEY k, REFPROPVARIANT v) { UNUSED(t); UNUSED(k); UNUSED(v); return STG_E_ACCESSDENIED; }
static HRESULT WINAPI pr_commit(IPropertyStore *t) { UNUSED(t); return STG_E_ACCESSDENIED; }
static const IPropertyStoreVtbl pr_table = { pr_query, pr_ref, pr_ref, pr_count, pr_at, pr_get, pr_set, pr_commit };

static HRESULT WINAPI de_query(IMMDevice *t, REFIID i, void **o) { if (!o) return E_POINTER; *o = NULL; if (SAME(i, &IID_IMMEndpoint)) return got(o, &DEVD(t)->e); return SAME(i, &IID_IUnknown) || SAME(i, &IID_IMMDevice) ? got(o, t) : E_NOINTERFACE; }
static HRESULT WINAPI de_activate(IMMDevice *t, REFIID i, DWORD x, PROPVARIANT *p, void **o)
{
	static const GUID ds = { 0x279afa83, 0x4981, 0x11ce, { 0xa5, 0x21, 0x00, 0x20, 0xaf, 0x0b, 0xe5, 0x60 } }, ds8 = { 0xc50a7e93, 0xf395, 0x4834, { 0x9e, 0xf6, 0x7f, 0xa9, 0x9d, 0xe5, 0x09, 0x66 } };
	UNUSED(x); UNUSED(p);
	if (!o) return E_POINTER;
	*o = NULL;
	int dir = DEVD(t)->dir;
	if (SAME(i, &IID_IAudioClient) || SAME(i, &IID_IAudioClient2) || SAME(i, &IID_IAudioClient3)) return client_new(dir, i, o);
	if (!dir && (SAME(i, &ds) || SAME(i, &ds8))) {
		HRESULT (WINAPI *make)(LPCGUID, void **, IUnknown *);
		HMODULE m = LoadLibraryW(L"dsound.dll");
		if (m && (*(FARPROC *)&make = GetProcAddress(m, "DirectSoundCreate8"))) return make(NULL, o, NULL);
	}
	return manager_get(dir, i, o);
}
static HRESULT WINAPI de_props(IMMDevice *t, DWORD a, IPropertyStore **o) { UNUSED(a); if (!o) return E_POINTER; *o = &DEVD(t)->p; return S_OK; }
static HRESULT WINAPI de_id(IMMDevice *t, LPWSTR *o) { return text_out(o, ids[DEVD(t)->dir]); }
static HRESULT WINAPI de_state(IMMDevice *t, DWORD *s) { if (!s) return E_POINTER; *s = SndRtxThere(DEVD(t)->dir) ? DEVICE_STATE_ACTIVE : DEVICE_STATE_NOTPRESENT; return S_OK; }
static const IMMDeviceVtbl de_table = { de_query, de_ref, de_ref, de_activate, de_props, de_id, de_state };
static HRESULT WINAPI ep_query(IMMEndpoint *t, REFIID i, void **o) { if (o && SAME(i, &IID_IMMEndpoint)) return got(o, t); return de_query(&DEVE(t)->d, i, o); }
static HRESULT WINAPI ep_flow(IMMEndpoint *t, EDataFlow *f) { if (!f) return E_POINTER; *f = DEVE(t)->dir ? eCapture : eRender; return S_OK; }
static const IMMEndpointVtbl ep_table = { ep_query, ep_ref, ep_ref, ep_flow };
static struct device devs[2] = { { { &de_table }, { &ep_table }, { &pr_table }, RXSND_OUT }, { { &de_table }, { &ep_table }, { &pr_table }, RXSND_IN } };

/* ---- the lists ------------------------------------------------------------------------------------------------------------------ */

struct some { IMMDeviceCollection i; UINT n; struct device *d[2]; };
FOREVER(co_ref, IMMDeviceCollection)
static HRESULT WINAPI co_query(IMMDeviceCollection *t, REFIID i, void **o) { if (!o) return E_POINTER; *o = NULL; return SAME(i, &IID_IUnknown) || SAME(i, &IID_IMMDeviceCollection) ? got(o, t) : E_NOINTERFACE; }
static HRESULT WINAPI co_count(IMMDeviceCollection *t, UINT *n) { if (!n) return E_POINTER; *n = ((struct some *)t)->n; return S_OK; }
static HRESULT WINAPI co_item(IMMDeviceCollection *t, UINT i, IMMDevice **o) { if (!o) return E_POINTER; *o = NULL; if (i >= ((struct some *)t)->n) return E_INVALIDARG; *o = &((struct some *)t)->d[i]->d; return S_OK; }
static const IMMDeviceCollectionVtbl co_table = { co_query, co_ref, co_ref, co_count, co_item };
/* every list there can be */
static struct some lists[4] = { { { &co_table }, 0, { 0 } }, { { &co_table }, 1, { &devs[0] } }, { { &co_table }, 1, { &devs[1] } }, { { &co_table }, 2, { &devs[0], &devs[1] } } };

FOREVER(en_ref, IMMDeviceEnumerator)
static HRESULT WINAPI en_query(IMMDeviceEnumerator *t, REFIID i, void **o) { if (!o) return E_POINTER; *o = NULL; return SAME(i, &IID_IUnknown) || SAME(i, &IID_IMMDeviceEnumerator) ? got(o, t) : E_NOINTERFACE; }
static HRESULT WINAPI en_list(IMMDeviceEnumerator *t, EDataFlow f, DWORD m, IMMDeviceCollection **o)
{
	UNUSED(t);
	if (!o) return E_POINTER;
	*o = NULL;
	if ((unsigned)f > eAll || !m || m & ~(DWORD)DEVICE_STATEMASK_ALL) return E_INVALIDARG;
	int k = 0;
	if (m & DEVICE_STATE_ACTIVE) { if (f != eCapture && SndRtxThere(RXSND_OUT)) k |= 1; if (f != eRender && SndRtxThere(RXSND_IN)) k |= 2; }
	*o = &lists[k].i;
	return S_OK;
}
static HRESULT WINAPI en_default(IMMDeviceEnumerator *t, EDataFlow f, ERole r, IMMDevice **o)
{
	UNUSED(t);
	if (!o) return E_POINTER;
	*o = NULL;
	if ((f != eRender && f != eCapture) || (unsigned)r > eCommunications) return E_INVALIDARG;
	int dir = f == eCapture;
	if (!SndRtxThere(dir)) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
	*o = &devs[dir].d;
	return S_OK;
}
static HRESULT WINAPI en_get(IMMDeviceEnumerator *t, LPCWSTR id, IMMDevice **o)
{
	UNUSED(t);
	if (!id || !o) return E_POINTER;
	*o = NULL;
	for (int i = 0; i < 2; i++) if (!_wcsicmp(id, ids[i])) { *o = &devs[i].d; return S_OK; }
	return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
}
static IMMNotificationClient *listeners[16];
static CRITICAL_SECTION lock = { .DebugInfo = (void *)-1, .LockCount = -1 };
static HRESULT WINAPI en_listen(IMMDeviceEnumerator *t, IMMNotificationClient *c)
{
	HRESULT r = E_OUTOFMEMORY;
	UNUSED(t);
	if (!c) return E_POINTER;
	EnterCriticalSection(&lock);
	for (int i = 0; i < COUNT(listeners); i++) if (!listeners[i]) { listeners[i] = c; IMMNotificationClient_AddRef(c); r = S_OK; break; }
	LeaveCriticalSection(&lock);
	return r;
}
static HRESULT WINAPI en_unlisten(IMMDeviceEnumerator *t, IMMNotificationClient *c)
{
	BOOL found = FALSE;
	UNUSED(t);
	if (!c) return E_POINTER;
	EnterCriticalSection(&lock);
	for (int i = 0; i < COUNT(listeners) && !found; i++) if (listeners[i] == c) { listeners[i] = NULL; found = TRUE; }
	LeaveCriticalSection(&lock);
	if (found) IMMNotificationClient_Release(c);
	return found ? S_OK : E_NOTFOUND;
}
static const IMMDeviceEnumeratorVtbl en_table = { en_query, en_ref, en_ref, en_list, en_default, en_get, en_listen, en_unlisten };
static IMMDeviceEnumerator enumerator = { &en_table };

FOREVER(fa_ref, IClassFactory)
static HRESULT WINAPI fa_query(IClassFactory *t, REFIID i, void **o) { if (!o) return E_POINTER; *o = NULL; return SAME(i, &IID_IUnknown) || SAME(i, &IID_IClassFactory) ? got(o, t) : E_NOINTERFACE; }
static HRESULT WINAPI fa_make(IClassFactory *t, IUnknown *u, REFIID i, void **o) { UNUSED(t); if (!o) return E_POINTER; *o = NULL; return u ? CLASS_E_NOAGGREGATION : en_query(&enumerator, i, o); }
static HRESULT WINAPI fa_lock(IClassFactory *t, BOOL b) { UNUSED(t); UNUSED(b); return S_OK; }
static IClassFactoryVtbl fa_table = { fa_query, fa_ref, fa_ref, fa_make, fa_lock };
static IClassFactory factory = { &fa_table };
EXPORT HRESULT WINAPI DllGetClassObject(REFCLSID c, REFIID i, LPVOID *o)
{
	static const GUID me = { 0xbcde0395, 0xe52f, 0x467c, { 0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e } };
	if (!o) return E_POINTER;
	*o = NULL;
	return SAME(c, &me) ? fa_query(&factory, i, o) : CLASS_E_CLASSNOTAVAILABLE;
}
EXPORT HRESULT WINAPI DllCanUnloadNow(void) { return S_FALSE; }

/* ---- ActivateAudioInterfaceAsync ----------------------------------------------------------------------------------------------------- */

struct later { IActivateAudioInterfaceAsyncOperation i; LONG refs; HRESULT r; IUnknown *what; IActivateAudioInterfaceCompletionHandler *h; };
static HRESULT WINAPI la_query(IActivateAudioInterfaceAsyncOperation *t, REFIID i, void **o) { *o = NULL; return SAME(i, &IID_IUnknown) || SAME(i, &IID_IActivateAudioInterfaceAsyncOperation) || SAME(i, &IID_IAgileObject) ? got(o, t) : E_NOINTERFACE; }
static ULONG WINAPI la_add(IActivateAudioInterfaceAsyncOperation *t) { return (ULONG)InterlockedIncrement(&((struct later *)t)->refs); }
static ULONG WINAPI la_release(IActivateAudioInterfaceAsyncOperation *t) { struct later *l = (struct later *)t; LONG n = InterlockedDecrement(&l->refs); if (!n) { if (l->what) IUnknown_Release(l->what); mem_put(l); } return (ULONG)n; }
static HRESULT WINAPI la_result(IActivateAudioInterfaceAsyncOperation *t, HRESULT *r, IUnknown **o) { struct later *l = (struct later *)t; if (!r || !o) return E_POINTER; *r = l->r; *o = l->what; if (l->what) IUnknown_AddRef(l->what); return S_OK; }
static const IActivateAudioInterfaceAsyncOperationVtbl la_table = { la_query, la_add, la_release, la_result };
static DWORD WINAPI la_thread(void *p)
{
	struct later *l = p;
	CoInitializeEx(NULL, COINIT_MULTITHREADED);
	l->h->lpVtbl->ActivateCompleted(l->h, &l->i);
	l->h->lpVtbl->Release(l->h);
	la_release(&l->i);
	CoUninitialize();
	return 0;
}
EXPORT HRESULT WINAPI ActivateAudioInterfaceAsync(LPCWSTR id, REFIID i, PROPVARIANT *p, IActivateAudioInterfaceCompletionHandler *h, IActivateAudioInterfaceAsyncOperation **o)
{
	if (!id || !h || !o) return E_POINTER;
	*o = NULL;
	struct later *l = mem_get(sizeof *l);
	if (!l) return E_OUTOFMEMORY;
	l->i.lpVtbl = &la_table;
	l->refs = 2;
	l->h = h;
	h->lpVtbl->AddRef(h);
	/* a device's id, or the GUID of "the default one" */
	int dir = !_wcsicmp(id, ids[1]) || wcsstr(id, L"2EEF81BE-33FA-4800-9670-1CD474972C3F") || wcsstr(id, L"2eef81be-33fa-4800-9670-1cd474972c3f");
	l->r = SndRtxThere(dir) ? de_activate(&devs[dir].d, i, CLSCTX_ALL, p, (void **)&l->what) : HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
	HANDLE t = CreateThread(NULL, 0, la_thread, l, 0, NULL);
	if (!t) { h->lpVtbl->Release(h); l->refs = 1; la_release(&l->i); return E_OUTOFMEMORY; }
	CloseHandle(t);
	*o = &l->i;
	return S_OK;
}

HINSTANCE self;
BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID r) { UNUSED(r); if (why == DLL_PROCESS_ATTACH) { self = h; DisableThreadLibraryCalls(h); } return TRUE; }
