/* SPDX-License-Identifier: EUPL-1.2 */
/* audio.h: what the files of mmdevapi.dll share */
#ifndef RANIX_WIN_AUDIO_H
#define RANIX_WIN_AUDIO_H
#define COBJMACROS
#define CONST_VTABLE
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#define NTDDI_VERSION 0x0A000006
#include "nt.h"
#include <objbase.h>
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <endpointvolume.h>
#include "guidll.h"
#include "rxsnd.h"
#define SNDCORE_SELF
#include "sndcore.h"
#define SAME(a, b) (!memcmp(a, b, sizeof(GUID)))
static inline HRESULT got(void **out, void *p) { *out = p; IUnknown_AddRef((IUnknown *)p); return S_OK; }
static inline HRESULT text_out(LPWSTR *o, const WCHAR *s) { if (!o) return E_POINTER; *o = CoTaskMemAlloc((wcslen(s) + 1) * 2); if (!*o) return E_OUTOFMEMORY; wcscpy(*o, s); return S_OK; }
/* objects that are always there */
#define FOREVER(name, T) static ULONG WINAPI name(T *t) { UNUSED(t); return 2; }

/* the headers only name this one */
typedef struct IAudioMeterInformationVtbl {
	HRESULT (WINAPI *QueryInterface)(IAudioMeterInformation *, REFIID, void **);
	ULONG (WINAPI *AddRef)(IAudioMeterInformation *), (WINAPI *Release)(IAudioMeterInformation *);
	HRESULT (WINAPI *GetPeakValue)(IAudioMeterInformation *, float *);
	HRESULT (WINAPI *GetMeteringChannelCount)(IAudioMeterInformation *, UINT *);
	HRESULT (WINAPI *GetChannelsPeakValues)(IAudioMeterInformation *, UINT32, float *);
	HRESULT (WINAPI *QueryHardwareSupport)(IAudioMeterInformation *, DWORD *);
} IAudioMeterInformationVtbl;
struct IAudioMeterInformation { const IAudioMeterInformationVtbl *lpVtbl; };

struct session;
struct session *session_of(int dir, LPCGUID);
HRESULT session_get(struct session *, REFIID, void **);
HRESULT client_new(int dir, REFIID, void **);
HRESULT manager_get(int dir, REFIID, void **);
void mix_format(int dir, WAVEFORMATEXTENSIBLE *);
/* all streams of a session take its volume */
void clients_volume(struct session *);
float session_gain(const struct session *, int ch);
int session_streams(const struct session *, BOOL running);
extern HINSTANCE self;
#endif
