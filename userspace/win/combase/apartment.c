/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * apartment.c: CoInitialize and what threads know about COM.
 *
 * Objects live in one process here and calls go straight to them, whatever
 * apartment they were made in: there are no proxies between threads.
 */
#include "com.h"
#include <ctxtcall.h>

const GUID IID_IContextCallback = { 0x1da, 0, 0, { 0xc0, 0, 0, 0, 0, 0, 0, 0x46 } };

static DWORD slot = TLS_OUT_OF_INDEXES;
LONG mta_users;
static LONG sta_made;

struct apt *apt_get(BOOL make)
{
	if (slot == TLS_OUT_OF_INDEXES) return NULL;
	DWORD e = GetLastError();
	struct apt *a = TlsGetValue(slot);
	if (!a && make && (a = mem_get(sizeof *a))) { a->token = (ULONG_PTR)a; TlsSetValue(slot, a); }
	SetLastError(e);
	return a;
}

EXPORT HRESULT WINAPI CoInitializeEx(LPVOID r, DWORD f)
{
	struct apt *a = apt_get(TRUE);
	int k = f & COINIT_APARTMENTTHREADED ? 1 : 2;
	if (r) return E_INVALIDARG;
	if (!a) return E_OUTOFMEMORY;
	if (a->count) { if (a->kind != k) return RPC_E_CHANGED_MODE; a->count++; return S_FALSE; }
	a->kind = k;
	a->count = 1;
	if (k == 2) InterlockedIncrement(&mta_users); else InterlockedIncrement(&sta_made);
	return S_OK;
}
EXPORT HRESULT WINAPI CoInitialize(LPVOID r) { return CoInitializeEx(r, COINIT_APARTMENTTHREADED); }
EXPORT void WINAPI CoUninitialize(void)
{
	struct apt *a = apt_get(FALSE);
	if (!a || !a->count || --a->count) return;
	if (a->kind == 2) InterlockedDecrement(&mta_users);
	a->kind = 0;
	if (a->state) { IUnknown *u = a->state; a->state = NULL; IUnknown_Release(u); }
	if (a->filter) { IUnknown *u = a->filter; a->filter = NULL; IUnknown_Release(u); }
}
EXPORT HRESULT WINAPI CoIncrementMTAUsage(CO_MTA_USAGE_COOKIE *c) { if (!c) return E_INVALIDARG; InterlockedIncrement(&mta_users); *c = (CO_MTA_USAGE_COOKIE)(ULONG_PTR)0x4d54; return S_OK; }
EXPORT HRESULT WINAPI CoDecrementMTAUsage(CO_MTA_USAGE_COOKIE c) { if (!c) return E_INVALIDARG; InterlockedDecrement(&mta_users); return S_OK; }

EXPORT HRESULT WINAPI CoGetApartmentType(APTTYPE *t, APTTYPEQUALIFIER *q)
{
	const struct apt *a = apt_get(FALSE);
	if (!t || !q) return E_INVALIDARG;
	*q = APTTYPEQUALIFIER_NONE;
	*t = APTTYPE_CURRENT;
	if (a && a->count) { *t = a->kind == 1 ? sta_made == 1 ? APTTYPE_MAINSTA : APTTYPE_STA : APTTYPE_MTA; return S_OK; }
	if (mta_users > 0) { *t = APTTYPE_MTA; *q = APTTYPEQUALIFIER_IMPLICIT_MTA; return S_OK; }
	return CO_E_NOTINITIALIZED;
}

/* the object a thread's context is: it only answers what kind of thread this is and calls functions */
static HRESULT WINAPI ctx_query(IComThreadingInfo *t, REFIID i, void **o);
static ULONG WINAPI ctx_ref(IComThreadingInfo *t) { UNUSED(t); return 2; }
static HRESULT WINAPI ctx_apt(IComThreadingInfo *t, APTTYPE *a) { APTTYPEQUALIFIER q; UNUSED(t); return CoGetApartmentType(a, &q); }
static HRESULT WINAPI ctx_kind(IComThreadingInfo *t, THDTYPE *k) { const struct apt *a = apt_get(FALSE); UNUSED(t); if (!k) return E_INVALIDARG; *k = a && a->kind == 1 ? THDTYPE_PROCESSMESSAGES : THDTYPE_BLOCKMESSAGES; return S_OK; }
static GUID logical;
static HRESULT WINAPI ctx_id(IComThreadingInfo *t, GUID *g) { UNUSED(t); if (!g) return E_INVALIDARG; *g = logical; g->Data1 = GetCurrentThreadId(); return S_OK; }
static HRESULT WINAPI ctx_setid(IComThreadingInfo *t, REFGUID g) { UNUSED(t); logical = *g; return S_OK; }
static IComThreadingInfoVtbl ctx_table = { ctx_query, ctx_ref, ctx_ref, ctx_apt, ctx_kind, ctx_id, ctx_setid };
static IComThreadingInfo ctx = { &ctx_table };

static HRESULT WINAPI cb_query(IContextCallback *t, REFIID i, void **o) { UNUSED(t); return ctx_query(&ctx, i, o); }
static ULONG WINAPI cb_ref(IContextCallback *t) { UNUSED(t); return 2; }
static HRESULT WINAPI cb_call(IContextCallback *t, PFNCONTEXTCALL f, ComCallData *d, REFIID i, int n, IUnknown *u) { UNUSED(t); UNUSED(i); UNUSED(n); UNUSED(u); return f ? f(d) : E_POINTER; }
static IContextCallbackVtbl cb_table = { cb_query, cb_ref, cb_ref, cb_call };
static IContextCallback cb = { &cb_table };

static HRESULT WINAPI ctx_query(IComThreadingInfo *t, REFIID i, void **o)
{
	UNUSED(t);
	*o = NULL;
	if (SAME(i, &IID_IUnknown) || SAME(i, &IID_IComThreadingInfo)) *o = &ctx;
	else if (SAME(i, &IID_IContextCallback)) *o = &cb;
	return *o ? S_OK : E_NOINTERFACE;
}
EXPORT HRESULT WINAPI CoGetObjectContext(REFIID i, LPVOID *o)
{
	APTTYPE a;
	APTTYPEQUALIFIER q;
	if (!o) return E_POINTER;
	*o = NULL;
	HRESULT r = CoGetApartmentType(&a, &q);
	return FAILED(r) ? r : ctx_query(&ctx, i, o);
}
EXPORT HRESULT WINAPI CoGetContextToken(ULONG_PTR *t)
{
	const struct apt *a = apt_get(FALSE);
	if (!t) return E_POINTER;
	if ((!a || !a->count) && mta_users <= 0) return CO_E_NOTINITIALIZED;
	/* one context for all of the multithreaded apartment, one for each other thread */
	*t = a && a->kind == 1 ? a->token : (ULONG_PTR)&ctx;
	return S_OK;
}
EXPORT HRESULT WINAPI CoGetDefaultContext(APTTYPE t, REFIID i, void **o) { UNUSED(t); return ctx_query(&ctx, i, o); }
EXPORT HRESULT WINAPI CoGetCurrentLogicalThreadId(GUID *g) { return ctx_id(NULL, g); }
EXPORT DWORD WINAPI CoGetCurrentProcess(void) { return GetCurrentProcessId() << 8 | 1; }
EXPORT HRESULT WINAPI CoGetCallState(int i, PULONG o) { UNUSED(i); if (o) *o = 0; return E_NOTIMPL; }
EXPORT HRESULT WINAPI CoGetCallContext(REFIID i, void **o) { UNUSED(i); if (o) *o = NULL; return RPC_E_CALL_COMPLETE; }
EXPORT HRESULT WINAPI CoSwitchCallContext(IUnknown *n, IUnknown **o) { UNUSED(n); if (o) *o = NULL; return S_OK; }
EXPORT HRESULT WINAPI CoGetCallerTID(LPDWORD t) { if (!t) return E_INVALIDARG; *t = 0; return S_FALSE; }
EXPORT HRESULT WINAPI CoImpersonateClient(void) { return RPC_E_CALL_COMPLETE; }
EXPORT HRESULT WINAPI CoRevertToSelf(void) { return S_OK; }
EXPORT HRESULT WINAPI CoGetApartmentID(APTTYPE t, HSTRING *o) { UNUSED(t); UNUSED(o); return E_NOTIMPL; }
EXPORT HRESULT WINAPI CoEnableCallCancellation(LPVOID r) { UNUSED(r); return S_OK; }
EXPORT HRESULT WINAPI CoDisableCallCancellation(LPVOID r) { UNUSED(r); return S_OK; }
EXPORT HRESULT WINAPI CoCancelCall(DWORD t, ULONG s) { UNUSED(t); UNUSED(s); return E_NOINTERFACE; }
EXPORT HRESULT WINAPI CoTestCancel(void) { return RPC_S_CALLPENDING; }
EXPORT HRESULT WINAPI CoGetCancelObject(DWORD t, REFIID i, void **o) { UNUSED(t); UNUSED(i); if (o) *o = NULL; return E_NOINTERFACE; }
EXPORT HRESULT WINAPI CoSetCancelObject(IUnknown *u) { UNUSED(u); return S_OK; }

/* ---- security: everything is in this process ---------------------------------------------------------------------------- */

EXPORT HRESULT WINAPI CoInitializeSecurity(PSECURITY_DESCRIPTOR s, LONG n, SOLE_AUTHENTICATION_SERVICE *a, void *r, DWORD l, DWORD i, void *al, DWORD c, void *r3) { UNUSED(s); UNUSED(n); UNUSED(a); UNUSED(r); UNUSED(l); UNUSED(i); UNUSED(al); UNUSED(c); UNUSED(r3); return S_OK; }
EXPORT HRESULT WINAPI CoSetProxyBlanket(IUnknown *p, DWORD n, DWORD z, OLECHAR *s, DWORD l, DWORD i, RPC_AUTH_IDENTITY_HANDLE a, DWORD c) { UNUSED(p); UNUSED(n); UNUSED(z); UNUSED(s); UNUSED(l); UNUSED(i); UNUSED(a); UNUSED(c); return S_OK; }
EXPORT HRESULT WINAPI CoQueryProxyBlanket(IUnknown *p, DWORD *n, DWORD *z, LPOLESTR *s, DWORD *l, DWORD *i, RPC_AUTH_IDENTITY_HANDLE *a, DWORD *c) { UNUSED(p); UNUSED(n); UNUSED(z); UNUSED(s); UNUSED(l); UNUSED(i); UNUSED(a); UNUSED(c); return E_NOINTERFACE; }
EXPORT HRESULT WINAPI CoQueryClientBlanket(DWORD *n, DWORD *z, LPOLESTR *s, DWORD *l, DWORD *i, RPC_AUTHZ_HANDLE *a, DWORD *c) { UNUSED(n); UNUSED(z); UNUSED(s); UNUSED(l); UNUSED(i); UNUSED(a); UNUSED(c); return RPC_E_CALL_COMPLETE; }
EXPORT HRESULT WINAPI CoCopyProxy(IUnknown *p, IUnknown **o) { if (!p || !o) return E_INVALIDARG; *o = p; IUnknown_AddRef(p); return S_OK; }
EXPORT HRESULT WINAPI CoQueryAuthenticationServices(DWORD *n, SOLE_AUTHENTICATION_SERVICE **a) { if (n) *n = 0; if (a) *a = NULL; return S_OK; }

/* ---- waiting: a single-threaded one goes on answering messages of other threads --------------------------------------- */

EXPORT HRESULT WINAPI CoWaitForMultipleHandles(DWORD f, DWORD ms, ULONG n, LPHANDLE h, LPDWORD idx)
{
	const struct apt *a = apt_get(FALSE);
	DWORD (WINAPI *mw)(DWORD, const HANDLE *, DWORD, DWORD, DWORD) = NULL;
	BOOL (WINAPI *pk)(LPMSG, HWND, UINT, UINT, UINT) = NULL;
	if (!idx || (n && !h)) return E_INVALIDARG;
	*idx = 0;
	if (!n) return RPC_E_NO_SYNC;
	if (a && a->kind == 1) {
		HMODULE u = GetModuleHandleW(L"user32.dll");
		if (u) { mw = (void *)GetProcAddress(u, "MsgWaitForMultipleObjectsEx"); pk = (void *)GetProcAddress(u, "PeekMessageW"); }
	}
	ULONGLONG end = GetTickCount64() + ms;
	for (;;) {
		DWORD left = ms == INFINITE ? INFINITE : (DWORD)(end > GetTickCount64() ? end - GetTickCount64() : 0), r;
		if (mw && pk) {
			r = mw(n, h, left, f & COWAIT_DISPATCH_WINDOW_MESSAGES ? QS_ALLINPUT : QS_SENDMESSAGE, (f & COWAIT_WAITALL ? MWMO_WAITALL : 0) | (f & COWAIT_ALERTABLE ? MWMO_ALERTABLE : 0) | MWMO_INPUTAVAILABLE);
			if (r == WAIT_OBJECT_0 + n) {
				MSG m;
				if (f & COWAIT_DISPATCH_WINDOW_MESSAGES) {
					void (WINAPI *dm)(const MSG *) = (void *)GetProcAddress(GetModuleHandleW(L"user32.dll"), "DispatchMessageW");
					while (pk(&m, NULL, 0, 0, PM_REMOVE)) { if (m.message == WM_QUIT) { void (WINAPI *q)(int) = (void *)GetProcAddress(GetModuleHandleW(L"user32.dll"), "PostQuitMessage"); q((int)m.wParam); return RPC_S_CALLPENDING; } dm(&m); }
				} else pk(&m, NULL, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
				continue;
			}
		} else r = WaitForMultipleObjectsEx(n, h, (f & COWAIT_WAITALL) != 0, left, (f & COWAIT_ALERTABLE) != 0);
		if (r == WAIT_TIMEOUT) return RPC_S_CALLPENDING;
		if (r == WAIT_FAILED) return HRESULT_FROM_WIN32(GetLastError());
		*idx = r;
		return S_OK;
	}
}
EXPORT HRESULT WINAPI CoWaitForMultipleObjects(DWORD f, DWORD ms, ULONG n, const HANDLE *h, LPDWORD idx) { return CoWaitForMultipleHandles(f & ~(DWORD)COWAIT_DISPATCH_CALLS, ms, n, (LPHANDLE)h, idx); }

EXPORT HRESULT WINAPI CoRegisterMessageFilter(LPMESSAGEFILTER n, LPMESSAGEFILTER *o)
{
	struct apt *a = apt_get(TRUE);
	if (!a || a->kind != 1) return CO_E_NOT_SUPPORTED;
	if (n) IMessageFilter_AddRef(n);
	if (o) *o = (LPMESSAGEFILTER)a->filter; else if (a->filter) IUnknown_Release(a->filter);
	a->filter = (IUnknown *)n;
	return S_OK;
}
EXPORT HRESULT WINAPI CoRegisterInitializeSpy(IInitializeSpy *s, ULARGE_INTEGER *c) { UNUSED(s); if (!c) return E_INVALIDARG; c->QuadPart = 1; return S_OK; }
EXPORT HRESULT WINAPI CoRevokeInitializeSpy(ULARGE_INTEGER c) { UNUSED(c); return S_OK; }

/* where ole32 keeps what belongs to a thread */
EXPORT IUnknown **WINAPI ComRtxThreadState(void) { struct apt *a = apt_get(TRUE); return a ? &a->state : NULL; }

BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID r)
{
	UNUSED(h); UNUSED(r);
	if (why == DLL_PROCESS_ATTACH) { slot = TlsAlloc(); CoCreateGuid(&logical); }
	else if (why == DLL_THREAD_DETACH) { struct apt *a = apt_get(FALSE); if (a) { if (a->count && a->kind == 2) InterlockedDecrement(&mta_users); TlsSetValue(slot, NULL); mem_put(a); } }
	return TRUE;
}
