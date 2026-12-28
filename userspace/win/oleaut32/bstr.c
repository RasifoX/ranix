/* SPDX-License-Identifier: EUPL-1.2 */
/* bstr.c: strings that know their length: 8 bytes before the text, the last 4 of them the length in bytes */
#include "oa.h"

static BSTR make(const void *s, UINT bytes)
{
	BYTE *p = CoTaskMemAlloc((SIZE_T)bytes + 10);
	if (!p) return NULL;
	*(DWORD *)p = 0;
	*(DWORD *)(p + 4) = bytes;
	if (s) memcpy(p + 8, s, bytes); else memset(p + 8, 0, bytes);
	p[8 + bytes] = p[9 + bytes] = 0;
	return (BSTR)(p + 8);
}
EXPORT BSTR WINAPI SysAllocString(const OLECHAR *s) { return s ? make(s, (UINT)wcslen(s) * 2) : NULL; }
EXPORT BSTR WINAPI SysAllocStringLen(const OLECHAR *s, UINT n) { return n > 0x3ffffff0 ? NULL : make(s, n * 2); }
EXPORT BSTR WINAPI SysAllocStringByteLen(LPCSTR s, UINT n) { return n > 0x7fffffe0 ? NULL : make(s, n); }
EXPORT void WINAPI SysFreeString(BSTR s) { if (s) CoTaskMemFree((BYTE *)s - 8); }
EXPORT UINT WINAPI SysStringByteLen(BSTR s) { return s ? ((DWORD *)s)[-1] : 0; }
EXPORT UINT WINAPI SysStringLen(BSTR s) { return SysStringByteLen(s) / 2; }
EXPORT INT WINAPI SysReAllocStringLen(BSTR *b, const OLECHAR *s, UINT n) { if (!b) return FALSE; BSTR k = make(s, n * 2); if (!k) return FALSE; if (!s && *b) memcpy(k, *b, min(SysStringByteLen(*b), n * 2)); SysFreeString(*b); *b = k; return TRUE; }
EXPORT INT WINAPI SysReAllocString(BSTR *b, const OLECHAR *s) { return SysReAllocStringLen(b, s, s ? (UINT)wcslen(s) : 0); }
EXPORT HRESULT WINAPI SysAddRefString(BSTR s) { UNUSED(s); return E_NOTIMPL; }
EXPORT void WINAPI SysReleaseString(BSTR s) { UNUSED(s); }
EXPORT void WINAPI SetOaNoCache(void) { }
EXPORT HRESULT WINAPI VarBstrCat(BSTR a, BSTR b, LPBSTR o)
{
	UINT n = SysStringByteLen(a), m = SysStringByteLen(b);
	if (!o) return E_INVALIDARG;
	*o = make(NULL, n + m);
	if (!*o) return E_OUTOFMEMORY;
	memcpy(*o, a, n);
	memcpy((BYTE *)*o + n, b, m);
	return S_OK;
}
EXPORT HRESULT WINAPI VarBstrCmp(BSTR a, BSTR b, LCID l, ULONG f)
{
	UINT n = SysStringLen(a), m = SysStringLen(b);
	if (!n || !m) return n ? VARCMP_GT : m ? VARCMP_LT : VARCMP_EQ;
	return CompareStringW(l, f, a, (int)n, b, (int)m) - 1;
}
EXPORT HRESULT WINAPI VectorFromBstr(BSTR b, SAFEARRAY **o) { UINT n = SysStringByteLen(b); if (!o) return E_INVALIDARG; *o = SafeArrayCreateVector(VT_UI1, 0, n); if (!*o) return E_OUTOFMEMORY; memcpy((*o)->pvData, b, n); return S_OK; }
EXPORT HRESULT WINAPI BstrFromVector(SAFEARRAY *a, BSTR *o) { if (!a || !o || a->cDims != 1) return E_INVALIDARG; *o = make(a->pvData, a->rgsabound[0].cElements * a->cbElements); return *o ? S_OK : E_OUTOFMEMORY; }

/* ---- what went wrong, for whoever asks next ---------------------------------------------------------------------------- */

static DWORD slot = TLS_OUT_OF_INDEXES;
EXPORT HRESULT WINAPI SetErrorInfo(ULONG r, IErrorInfo *e) { UNUSED(r); IErrorInfo *o = TlsGetValue(slot); if (e) IErrorInfo_AddRef(e); TlsSetValue(slot, e); if (o) IErrorInfo_Release(o); return S_OK; }
EXPORT HRESULT WINAPI GetErrorInfo(ULONG r, IErrorInfo **o) { UNUSED(r); if (!o) return E_INVALIDARG; *o = TlsGetValue(slot); TlsSetValue(slot, NULL); return *o ? S_OK : S_FALSE; }
struct einfo { IErrorInfo i; ICreateErrorInfo c; LONG refs; GUID g; BSTR src, desc, file; DWORD ctx; };
#define CEI(p) CONTAINING_RECORD(p, struct einfo, c)
static HRESULT WINAPI ei_query(IErrorInfo *t, REFIID i, void **o)
{
	struct einfo *e = (struct einfo *)t;
	*o = NULL;
	if (SAME(i, &IID_IUnknown) || SAME(i, &IID_IErrorInfo)) return got(o, &e->i);
	return SAME(i, &IID_ICreateErrorInfo) ? got(o, &e->c) : E_NOINTERFACE;
}
static ULONG WINAPI ei_addref(IErrorInfo *t) { return (ULONG)InterlockedIncrement(&((struct einfo *)t)->refs); }
static ULONG WINAPI ei_release(IErrorInfo *t) { struct einfo *e = (struct einfo *)t; LONG n = InterlockedDecrement(&e->refs); if (!n) { SysFreeString(e->src); SysFreeString(e->desc); SysFreeString(e->file); mem_put(e); } return (ULONG)n; }
static HRESULT WINAPI ei_guid(IErrorInfo *t, GUID *g) { *g = ((struct einfo *)t)->g; return S_OK; }
static HRESULT WINAPI ei_src(IErrorInfo *t, BSTR *o) { *o = SysAllocString(((struct einfo *)t)->src); return S_OK; }
static HRESULT WINAPI ei_desc(IErrorInfo *t, BSTR *o) { *o = SysAllocString(((struct einfo *)t)->desc); return S_OK; }
static HRESULT WINAPI ei_file(IErrorInfo *t, BSTR *o) { *o = SysAllocString(((struct einfo *)t)->file); return S_OK; }
static HRESULT WINAPI ei_ctx(IErrorInfo *t, DWORD *o) { *o = ((struct einfo *)t)->ctx; return S_OK; }
static IErrorInfoVtbl ei_table = { ei_query, ei_addref, ei_release, ei_guid, ei_src, ei_desc, ei_file, ei_ctx };
static HRESULT WINAPI ce_query(ICreateErrorInfo *t, REFIID i, void **o) { return ei_query(&CEI(t)->i, i, o); }
static ULONG WINAPI ce_addref(ICreateErrorInfo *t) { return ei_addref(&CEI(t)->i); }
static ULONG WINAPI ce_release(ICreateErrorInfo *t) { return ei_release(&CEI(t)->i); }
static HRESULT put(BSTR *d, LPOLESTR s) { SysFreeString(*d); *d = SysAllocString(s); return *d || !s ? S_OK : E_OUTOFMEMORY; }
static HRESULT WINAPI ce_guid(ICreateErrorInfo *t, REFGUID g) { CEI(t)->g = *g; return S_OK; }
static HRESULT WINAPI ce_src(ICreateErrorInfo *t, LPOLESTR s) { return put(&CEI(t)->src, s); }
static HRESULT WINAPI ce_desc(ICreateErrorInfo *t, LPOLESTR s) { return put(&CEI(t)->desc, s); }
static HRESULT WINAPI ce_file(ICreateErrorInfo *t, LPOLESTR s) { return put(&CEI(t)->file, s); }
static HRESULT WINAPI ce_ctx(ICreateErrorInfo *t, DWORD c) { CEI(t)->ctx = c; return S_OK; }
static ICreateErrorInfoVtbl ce_table = { ce_query, ce_addref, ce_release, ce_guid, ce_src, ce_desc, ce_file, ce_ctx };
EXPORT HRESULT WINAPI CreateErrorInfo(ICreateErrorInfo **o) { struct einfo *e = mem_get(sizeof *e); if (!o) return E_INVALIDARG; if (!e) return E_OUTOFMEMORY; e->i.lpVtbl = &ei_table; e->c.lpVtbl = &ce_table; e->refs = 1; *o = &e->c; return S_OK; }

BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID r)
{
	UNUSED(h); UNUSED(r);
	if (why == DLL_PROCESS_ATTACH) slot = TlsAlloc();
	else if (why == DLL_THREAD_DETACH) SetErrorInfo(0, NULL);
	return TRUE;
}
