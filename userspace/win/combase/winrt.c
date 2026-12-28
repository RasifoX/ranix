/* SPDX-License-Identifier: EUPL-1.2 */
/* winrt.c: strings of the Windows Runtime, and its classes: there are none */
#include "com.h"

struct str { DWORD flags, len; LONG refs; DWORD pad; const WCHAR *s; WCHAR own[1]; };
#define BORROWED 1
_Static_assert(offsetof(struct str, own) == 24 && sizeof(HSTRING_HEADER) >= 24, "a reference fits into the header the caller gives");

EXPORT HRESULT WINAPI WindowsCreateString(LPCWSTR s, UINT32 n, HSTRING *o)
{
	if (!o) return E_INVALIDARG;
	*o = NULL;
	if (!n) return S_OK;
	if (!s) return E_POINTER;
	struct str *t = mem_raw(sizeof *t + (SIZE_T)n * 2);
	if (!t) return E_OUTOFMEMORY;
	*t = (struct str){ 0, n, 1, 0, t->own, { 0 } };
	memcpy(t->own, s, (SIZE_T)n * 2);
	t->own[n] = 0;
	*o = (HSTRING)t;
	return S_OK;
}
EXPORT HRESULT WINAPI WindowsCreateStringReference(LPCWSTR s, UINT32 n, HSTRING_HEADER *h, HSTRING *o)
{
	if (!o || !h) return E_INVALIDARG;
	*o = NULL;
	if (!n) return S_OK;
	if (!s) return E_POINTER;
	if (s[n]) return E_INVALIDARG;
	struct str *t = (struct str *)h;
	t->flags = BORROWED;
	t->len = n;
	t->refs = 1;
	t->s = s;
	*o = (HSTRING)t;
	return S_OK;
}
EXPORT HRESULT WINAPI WindowsDeleteString(HSTRING h) { struct str *t = (struct str *)h; if (t && !(t->flags & BORROWED) && !InterlockedDecrement(&t->refs)) mem_put(t); return S_OK; }
EXPORT HRESULT WINAPI WindowsDuplicateString(HSTRING h, HSTRING *o)
{
	struct str *t = (struct str *)h;
	if (!o) return E_INVALIDARG;
	*o = h;
	if (!t) return S_OK;
	if (t->flags & BORROWED) return WindowsCreateString(t->s, t->len, o);
	InterlockedIncrement(&t->refs);
	return S_OK;
}
EXPORT UINT32 WINAPI WindowsGetStringLen(HSTRING h) { return h ? ((struct str *)h)->len : 0; }
EXPORT LPCWSTR WINAPI WindowsGetStringRawBuffer(HSTRING h, UINT32 *n) { const struct str *t = (const struct str *)h; if (n) *n = t ? t->len : 0; return t ? t->s : L""; }
EXPORT WINBOOL WINAPI WindowsIsStringEmpty(HSTRING h) { return !h || !((struct str *)h)->len; }
EXPORT HRESULT WINAPI WindowsStringHasEmbeddedNull(HSTRING h, WINBOOL *o) { const struct str *t = (const struct str *)h; if (!o) return E_INVALIDARG; *o = FALSE; if (t) for (DWORD i = 0; i < t->len; i++) if (!t->s[i]) *o = TRUE; return S_OK; }
EXPORT HRESULT WINAPI WindowsCompareStringOrdinal(HSTRING a, HSTRING b, INT32 *o)
{
	UINT32 n, m;
	const WCHAR *p = WindowsGetStringRawBuffer(a, &n), *q = WindowsGetStringRawBuffer(b, &m);
	if (!o) return E_INVALIDARG;
	*o = 0;
	for (UINT32 i = 0; i < min(n, m) && !*o; i++) *o = p[i] < q[i] ? -1 : p[i] > q[i];
	if (!*o) *o = n < m ? -1 : n > m;
	return S_OK;
}
EXPORT HRESULT WINAPI WindowsConcatString(HSTRING a, HSTRING b, HSTRING *o)
{
	UINT32 n, m;
	const WCHAR *p = WindowsGetStringRawBuffer(a, &n), *q = WindowsGetStringRawBuffer(b, &m);
	AUTOFREE WCHAR *t = mem_raw(((SIZE_T)n + m + 1) * 2);
	if (!o) return E_INVALIDARG;
	if (!t) return E_OUTOFMEMORY;
	memcpy(t, p, (SIZE_T)n * 2);
	memcpy(t + n, q, (SIZE_T)m * 2);
	return WindowsCreateString(t, n + m, o);
}
EXPORT HRESULT WINAPI WindowsSubstringWithSpecifiedLength(HSTRING h, UINT32 at, UINT32 n, HSTRING *o) { UINT32 k; const WCHAR *s = WindowsGetStringRawBuffer(h, &k); if (!o) return E_INVALIDARG; return at > k || n > k - at ? E_BOUNDS : WindowsCreateString(s + at, n, o); }
EXPORT HRESULT WINAPI WindowsSubstring(HSTRING h, UINT32 at, HSTRING *o) { UINT32 k; const WCHAR *s = WindowsGetStringRawBuffer(h, &k); if (!o) return E_INVALIDARG; return at > k ? E_BOUNDS : WindowsCreateString(s + at, k - at, o); }
EXPORT HRESULT WINAPI WindowsPreallocateStringBuffer(UINT32 n, WCHAR **b, HSTRING_BUFFER *h)
{
	if (!b || !h) return E_POINTER;
	struct str *t = mem_get(sizeof *t + (SIZE_T)n * 2);
	if (!t) return E_OUTOFMEMORY;
	*t = (struct str){ 0, n, 1, 0, t->own, { 0 } };
	*b = t->own;
	*h = (HSTRING_BUFFER)t;
	return S_OK;
}
EXPORT HRESULT WINAPI WindowsPromoteStringBuffer(HSTRING_BUFFER h, HSTRING *o) { struct str *t = (struct str *)h; if (!o) return E_POINTER; *o = NULL; if (t && !t->len) { mem_put(t); return S_OK; } *o = (HSTRING)t; return S_OK; }
EXPORT HRESULT WINAPI WindowsDeleteStringBuffer(HSTRING_BUFFER h) { mem_put(h); return S_OK; }

EXPORT HRESULT WINAPI RoInitialize(RO_INIT_TYPE t) { return CoInitializeEx(NULL, t == RO_INIT_SINGLETHREADED ? COINIT_APARTMENTTHREADED : COINIT_MULTITHREADED); }
EXPORT void WINAPI RoUninitialize(void) { CoUninitialize(); }
EXPORT HRESULT WINAPI RoGetActivationFactory(HSTRING name, REFIID i, void **o)
{
	UNUSED(i);
	if (o) *o = NULL;
	if (RtxTrace()) RtxLog("RoGetActivationFactory: no class %S", WindowsGetStringRawBuffer(name, NULL));
	return REGDB_E_CLASSNOTREG;
}
EXPORT HRESULT WINAPI RoActivateInstance(HSTRING name, IInspectable **o) { return RoGetActivationFactory(name, NULL, (void **)o); }
EXPORT HRESULT WINAPI RoRegisterActivationFactories(HSTRING *n, PFNGETACTIVATIONFACTORY *f, UINT32 k, RO_REGISTRATION_COOKIE *c) { UNUSED(n); UNUSED(f); UNUSED(k); if (c) *c = NULL; return S_OK; }
EXPORT void WINAPI RoRevokeActivationFactories(RO_REGISTRATION_COOKIE c) { UNUSED(c); }
EXPORT HRESULT WINAPI RoGetApartmentIdentifier(UINT64 *o) { ULONG_PTR t; if (!o) return E_INVALIDARG; HRESULT r = CoGetContextToken(&t); if (SUCCEEDED(r)) *o = t; return r; }
EXPORT HRESULT WINAPI RoRegisterForApartmentShutdown(IApartmentShutdown *c, UINT64 *id, APARTMENT_SHUTDOWN_REGISTRATION_COOKIE *k) { UNUSED(c); if (id) RoGetApartmentIdentifier(id); if (k) *k = NULL; return S_OK; }
EXPORT HRESULT WINAPI RoUnregisterForApartmentShutdown(APARTMENT_SHUTDOWN_REGISTRATION_COOKIE k) { UNUSED(k); return S_OK; }

static DWORD errflags;
EXPORT HRESULT WINAPI RoGetErrorReportingFlags(UINT32 *f) { if (!f) return E_POINTER; *f = errflags; return S_OK; }
EXPORT HRESULT WINAPI RoSetErrorReportingFlags(UINT32 f) { errflags = f; return S_OK; }
EXPORT WINBOOL WINAPI RoOriginateError(HRESULT e, HSTRING s) { UNUSED(s); return FAILED(e); }
EXPORT WINBOOL WINAPI RoOriginateErrorW(HRESULT e, UINT n, PCWSTR s) { UNUSED(n); UNUSED(s); return FAILED(e); }
EXPORT WINBOOL WINAPI RoOriginateLanguageException(HRESULT e, HSTRING s, IUnknown *u) { UNUSED(s); UNUSED(u); return FAILED(e); }
EXPORT WINBOOL WINAPI RoTransformError(HRESULT a, HRESULT b, HSTRING s) { UNUSED(s); return a != b; }
EXPORT HRESULT WINAPI GetRestrictedErrorInfo(IRestrictedErrorInfo **o) { if (!o) return E_POINTER; *o = NULL; return S_FALSE; }
EXPORT HRESULT WINAPI SetRestrictedErrorInfo(IRestrictedErrorInfo *i) { UNUSED(i); return S_OK; }
EXPORT void WINAPI RoClearError(void) { }
EXPORT HRESULT WINAPI RoReportUnhandledError(IRestrictedErrorInfo *i) { UNUSED(i); return S_OK; }
EXPORT HRESULT WINAPI RoCaptureErrorContext(HRESULT e) { UNUSED(e); return S_OK; }
EXPORT void WINAPI RoFailFastWithErrorContext(HRESULT e) { RaiseException((DWORD)e, EXCEPTION_NONCONTINUABLE, 0, NULL); }
EXPORT WINBOOL WINAPI RoIsErrorPropagationEnabled(void) { return FALSE; }
EXPORT HRESULT WINAPI RoGetMatchingRestrictedErrorInfo(HRESULT e, IRestrictedErrorInfo **o) { UNUSED(e); if (o) *o = NULL; return S_FALSE; }
EXPORT HRESULT WINAPI RoResolveRestrictedErrorInfoReference(PCWSTR s, IRestrictedErrorInfo **o) { UNUSED(s); if (o) *o = NULL; return E_NOTIMPL; }
