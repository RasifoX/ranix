/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * etw.c: providers of event tracing. No trace session can be started here, so
 * nobody listens: no provider is ever enabled, and an event goes nowhere,
 * which is a success in the documentation.
 */
#include "adv.h"
#include <evntprov.h>

#define PROVIDER 0x50545745u
struct provider { DWORD magic; };
static struct provider *provider(REGHANDLE h) { struct provider *p = (void *)(ULONG_PTR)h; return p && !(h & 7) && p->magic == PROVIDER ? p : NULL; }

EXPORT ULONG EVNTAPI EventRegister(LPCGUID id, PENABLECALLBACK cb, PVOID ctx, PREGHANDLE out)
{
	struct provider *p;
	(void)cb; (void)ctx;
	if (!id || !out) return ERROR_INVALID_PARAMETER;
	if (!(p = alloc(sizeof *p))) return ERROR_NOT_ENOUGH_MEMORY;
	p->magic = PROVIDER;
	*out = (REGHANDLE)(ULONG_PTR)p;
	return 0;
}
EXPORT ULONG EVNTAPI EventUnregister(REGHANDLE h) { struct provider *p = provider(h); if (!p) return ERROR_INVALID_HANDLE; p->magic = 0; release(p); return 0; }
EXPORT BOOLEAN EVNTAPI EventEnabled(REGHANDLE h, PCEVENT_DESCRIPTOR d) { (void)h; (void)d; return FALSE; }
EXPORT BOOLEAN EVNTAPI EventProviderEnabled(REGHANDLE h, UCHAR level, ULONGLONG key) { (void)h; (void)level; (void)key; return FALSE; }
static ULONG written(REGHANDLE h, const void *d, ULONG n, const void *data) { return !provider(h) ? ERROR_INVALID_HANDLE : !d || (n && !data) || n > MAX_EVENT_DATA_DESCRIPTORS ? ERROR_INVALID_PARAMETER : 0; }
EXPORT ULONG EVNTAPI EventWrite(REGHANDLE h, PCEVENT_DESCRIPTOR d, ULONG n, PEVENT_DATA_DESCRIPTOR data) { return written(h, d, n, data); }
EXPORT ULONG EVNTAPI EventWriteTransfer(REGHANDLE h, PCEVENT_DESCRIPTOR d, LPCGUID a, LPCGUID r, ULONG n, PEVENT_DATA_DESCRIPTOR data) { (void)a; (void)r; return written(h, d, n, data); }
EXPORT ULONG EVNTAPI EventWriteEx(REGHANDLE h, PCEVENT_DESCRIPTOR d, ULONG64 filter, ULONG f, LPCGUID a, LPCGUID r, ULONG n, PEVENT_DATA_DESCRIPTOR data) { (void)filter; (void)f; (void)a; (void)r; return written(h, d, n, data); }
EXPORT ULONG EVNTAPI EventWriteString(REGHANDLE h, UCHAR level, ULONGLONG key, PCWSTR s) { (void)level; (void)key; return written(h, s, 0, NULL); }
EXPORT ULONG EVNTAPI EventSetInformation(REGHANDLE h, EVENT_INFO_CLASS c, PVOID p, ULONG n) { return !provider(h) ? ERROR_INVALID_HANDLE : (ULONG)c >= MaxEventInfo || (n && !p) ? ERROR_INVALID_PARAMETER : 0; }

/* the activity of a thread is not kept; a new number can be had */
NTDLL BOOLEAN NTAPI RtxRandom(PVOID, SIZE_T);
EXPORT ULONG EVNTAPI EventActivityIdControl(ULONG code, LPGUID id)
{
	if (!id || code < EVENT_ACTIVITY_CTRL_GET_ID || code > EVENT_ACTIVITY_CTRL_CREATE_SET_ID) return ERROR_INVALID_PARAMETER;
	if (code != EVENT_ACTIVITY_CTRL_CREATE_ID) return ERROR_NOT_SUPPORTED;
	return RtxRandom(id, sizeof *id) ? 0 : ERROR_NOT_ENOUGH_MEMORY;
}
