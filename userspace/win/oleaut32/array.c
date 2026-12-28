/* SPDX-License-Identifier: EUPL-1.2 */
/* array.c: arrays that know their size, type and who is using them */
#include "oa.h"

/* before the descriptor there are 16 bytes: the interface number, or the type in the last 4 of them */
struct before { DWORD pad[3]; DWORD vt; };

UINT size_of(VARTYPE t)
{
	switch (t & VT_TYPEMASK) {
	case VT_I1: case VT_UI1: return 1;
	case VT_I2: case VT_UI2: case VT_BOOL: return 2;
	case VT_I4: case VT_UI4: case VT_R4: case VT_ERROR: case VT_INT: case VT_UINT: case VT_HRESULT: return 4;
	case VT_I8: case VT_UI8: case VT_R8: case VT_CY: case VT_DATE: case VT_BSTR: case VT_UNKNOWN: case VT_DISPATCH: case VT_INT_PTR: case VT_UINT_PTR: return 8;
	case VT_DECIMAL: return 16;
	case VT_VARIANT: return sizeof(VARIANT);
	}
	return 0;
}
static ULONG count(const SAFEARRAY *a) { ULONG n = 1; for (int i = 0; i < a->cDims; i++) n *= a->rgsabound[i].cElements; return a->cDims ? n : 0; }

static void element_clear(const SAFEARRAY *a, void *p)
{
	if (a->fFeatures & FADF_BSTR) SysFreeString(*(BSTR *)p);
	else if (a->fFeatures & (FADF_UNKNOWN | FADF_DISPATCH)) { if (*(IUnknown **)p) IUnknown_Release(*(IUnknown **)p); }
	else if (a->fFeatures & FADF_VARIANT) VariantClear(p);
}
static HRESULT element_copy(const SAFEARRAY *a, void *d, const void *s)
{
	if (a->fFeatures & FADF_BSTR) { BSTR b = *(BSTR *)s; *(BSTR *)d = b ? SysAllocStringByteLen((LPCSTR)b, SysStringByteLen(b)) : NULL; return !b || *(BSTR *)d ? S_OK : E_OUTOFMEMORY; }
	if (a->fFeatures & FADF_VARIANT) { VariantInit(d); return VariantCopy(d, (VARIANT *)s); }
	memcpy(d, s, a->cbElements);
	if (a->fFeatures & (FADF_UNKNOWN | FADF_DISPATCH) && *(IUnknown **)d) IUnknown_AddRef(*(IUnknown **)d);
	return S_OK;
}

EXPORT HRESULT WINAPI SafeArrayAllocDescriptor(UINT dims, SAFEARRAY **o)
{
	if (!dims || dims > 0xffff) return E_INVALIDARG;
	if (!o) return E_POINTER;
	BYTE *p = mem_get(sizeof(struct before) + sizeof(SAFEARRAY) + (dims - 1) * sizeof(SAFEARRAYBOUND));
	*o = NULL;
	if (!p) return E_OUTOFMEMORY;
	*o = (SAFEARRAY *)(p + sizeof(struct before));
	(*o)->cDims = (USHORT)dims;
	return S_OK;
}
EXPORT HRESULT WINAPI SafeArrayAllocDescriptorEx(VARTYPE t, UINT dims, SAFEARRAY **o)
{
	HRESULT r = SafeArrayAllocDescriptor(dims, o);
	if (FAILED(r)) return r;
	SAFEARRAY *a = *o;
	a->cbElements = size_of(t);
	a->fFeatures = t == VT_BSTR ? FADF_BSTR : t == VT_UNKNOWN ? FADF_UNKNOWN | FADF_HAVEIID : t == VT_DISPATCH ? FADF_DISPATCH | FADF_HAVEIID : t == VT_VARIANT ? FADF_VARIANT : t == VT_RECORD ? FADF_RECORD : FADF_HAVEVARTYPE;
	if (t == VT_BSTR || t == VT_VARIANT) a->fFeatures |= FADF_HAVEVARTYPE;
	struct before *b = (struct before *)a - 1;
	if (a->fFeatures & FADF_HAVEIID) memcpy(b, t == VT_UNKNOWN ? &IID_IUnknown : &IID_IDispatch, 16); else b->vt = t;
	return S_OK;
}
EXPORT HRESULT WINAPI SafeArrayAllocData(SAFEARRAY *a) { if (!a) return E_INVALIDARG; a->pvData = mem_get((SIZE_T)count(a) * a->cbElements + 1); return a->pvData ? S_OK : E_OUTOFMEMORY; }
EXPORT SAFEARRAY *WINAPI SafeArrayCreateEx(VARTYPE t, UINT dims, SAFEARRAYBOUND *b, PVOID ex)
{
	SAFEARRAY *a;
	UNUSED(ex);
	if (!b || !size_of(t) || FAILED(SafeArrayAllocDescriptorEx(t, dims, &a))) return NULL;
	for (UINT i = 0; i < dims; i++) a->rgsabound[i] = b[dims - 1 - i];     /* kept from the last to the first */
	if (FAILED(SafeArrayAllocData(a))) { SafeArrayDestroyDescriptor(a); return NULL; }
	return a;
}
EXPORT SAFEARRAY *WINAPI SafeArrayCreate(VARTYPE t, UINT dims, SAFEARRAYBOUND *b) { return SafeArrayCreateEx(t, dims, b, NULL); }
EXPORT SAFEARRAY *WINAPI SafeArrayCreateVector(VARTYPE t, LONG lo, ULONG n) { SAFEARRAYBOUND b = { n, lo }; return SafeArrayCreateEx(t, 1, &b, NULL); }
EXPORT SAFEARRAY *WINAPI SafeArrayCreateVectorEx(VARTYPE t, LONG lo, ULONG n, PVOID ex) { SAFEARRAYBOUND b = { n, lo }; return SafeArrayCreateEx(t, 1, &b, ex); }
EXPORT HRESULT WINAPI SafeArrayDestroyDescriptor(SAFEARRAY *a) { if (!a) return S_OK; if (a->cLocks) return DISP_E_ARRAYISLOCKED; mem_put((BYTE *)a - sizeof(struct before)); return S_OK; }
EXPORT HRESULT WINAPI SafeArrayDestroyData(SAFEARRAY *a)
{
	if (!a) return E_INVALIDARG;
	if (a->cLocks) return DISP_E_ARRAYISLOCKED;
	if (!a->pvData) return S_OK;
	ULONG n = count(a);
	if (a->fFeatures & (FADF_BSTR | FADF_UNKNOWN | FADF_DISPATCH | FADF_VARIANT)) for (ULONG i = 0; i < n; i++) element_clear(a, (BYTE *)a->pvData + (SIZE_T)i * a->cbElements);
	if (a->fFeatures & FADF_STATIC) memset(a->pvData, 0, (SIZE_T)n * a->cbElements);
	else { mem_put(a->pvData); a->pvData = NULL; }
	return S_OK;
}
EXPORT HRESULT WINAPI SafeArrayDestroy(SAFEARRAY *a) { if (!a) return S_OK; HRESULT r = SafeArrayDestroyData(a); return FAILED(r) ? r : SafeArrayDestroyDescriptor(a); }
EXPORT UINT WINAPI SafeArrayGetDim(SAFEARRAY *a) { return a ? a->cDims : 0; }
EXPORT UINT WINAPI SafeArrayGetElemsize(SAFEARRAY *a) { return a ? a->cbElements : 0; }
EXPORT HRESULT WINAPI SafeArrayGetLBound(SAFEARRAY *a, UINT d, LONG *o) { if (!a || !o) return E_INVALIDARG; if (!d || d > a->cDims) return DISP_E_BADINDEX; *o = a->rgsabound[a->cDims - d].lLbound; return S_OK; }
EXPORT HRESULT WINAPI SafeArrayGetUBound(SAFEARRAY *a, UINT d, LONG *o) { if (!a || !o) return E_INVALIDARG; if (!d || d > a->cDims) return DISP_E_BADINDEX; const SAFEARRAYBOUND *b = &a->rgsabound[a->cDims - d]; *o = b->lLbound + (LONG)b->cElements - 1; return S_OK; }
EXPORT HRESULT WINAPI SafeArrayLock(SAFEARRAY *a) { if (!a) return E_INVALIDARG; InterlockedIncrement((LONG *)&a->cLocks); return S_OK; }
EXPORT HRESULT WINAPI SafeArrayUnlock(SAFEARRAY *a) { if (!a) return E_INVALIDARG; if (InterlockedDecrement((LONG *)&a->cLocks) < 0) { InterlockedIncrement((LONG *)&a->cLocks); return E_UNEXPECTED; } return S_OK; }
EXPORT HRESULT WINAPI SafeArrayAccessData(SAFEARRAY *a, void **o) { if (!a || !o) return E_INVALIDARG; HRESULT r = SafeArrayLock(a); if (SUCCEEDED(r)) *o = a->pvData; return r; }
EXPORT HRESULT WINAPI SafeArrayUnaccessData(SAFEARRAY *a) { return SafeArrayUnlock(a); }
EXPORT HRESULT WINAPI SafeArrayAddRef(SAFEARRAY *a, PVOID *o) { UNUSED(a); if (o) *o = NULL; return S_OK; }
EXPORT void WINAPI SafeArrayReleaseData(PVOID p) { UNUSED(p); }
EXPORT void WINAPI SafeArrayReleaseDescriptor(SAFEARRAY *a) { UNUSED(a); }
EXPORT HRESULT WINAPI SafeArrayPtrOfIndex(SAFEARRAY *a, LONG *i, void **o)
{
	SIZE_T at = 0, step = 1;
	if (!a || !i || !o) return E_INVALIDARG;
	for (int d = 0; d < a->cDims; d++) {
		const SAFEARRAYBOUND *b = &a->rgsabound[a->cDims - 1 - d];
		LONG k = i[d] - b->lLbound;
		if (k < 0 || (ULONG)k >= b->cElements) return DISP_E_BADINDEX;
		at += (SIZE_T)k * step;
		step *= b->cElements;
	}
	*o = (BYTE *)a->pvData + at * a->cbElements;
	return S_OK;
}
EXPORT HRESULT WINAPI SafeArrayGetElement(SAFEARRAY *a, LONG *i, void *v) { void *p; HRESULT r = SafeArrayPtrOfIndex(a, i, &p); return FAILED(r) ? r : element_copy(a, v, p); }
EXPORT HRESULT WINAPI SafeArrayPutElement(SAFEARRAY *a, LONG *i, void *v)
{
	void *p;
	HRESULT r = SafeArrayPtrOfIndex(a, i, &p);
	if (FAILED(r)) return r;
	element_clear(a, p);
	/* strings and objects are given as they are, not as pointers to them */
	return element_copy(a, p, a->fFeatures & (FADF_BSTR | FADF_UNKNOWN | FADF_DISPATCH) ? (const void *)&v : v);
}
EXPORT HRESULT WINAPI SafeArrayCopyData(SAFEARRAY *a, SAFEARRAY *b)
{
	if (!a || !b || count(a) != count(b) || a->cbElements != b->cbElements) return E_INVALIDARG;
	for (ULONG i = 0, n = count(a); i < n; i++) { void *d = (BYTE *)b->pvData + (SIZE_T)i * a->cbElements; element_clear(b, d); HRESULT r = element_copy(a, d, (BYTE *)a->pvData + (SIZE_T)i * a->cbElements); if (FAILED(r)) return r; }
	return S_OK;
}
EXPORT HRESULT WINAPI SafeArrayCopy(SAFEARRAY *a, SAFEARRAY **o)
{
	if (!o) return E_INVALIDARG;
	*o = NULL;
	if (!a) return S_OK;
	HRESULT r = SafeArrayAllocDescriptor(a->cDims, o);
	if (FAILED(r)) return r;
	SAFEARRAY *b = *o;
	memcpy((struct before *)b - 1, (struct before *)a - 1, sizeof(struct before) + sizeof *a + (a->cDims - 1u) * sizeof(SAFEARRAYBOUND));
	b->fFeatures &= (USHORT)~(FADF_AUTO | FADF_STATIC | FADF_EMBEDDED | FADF_FIXEDSIZE);
	b->cLocks = 0;
	b->pvData = NULL;
	r = SafeArrayAllocData(b);
	if (SUCCEEDED(r)) r = SafeArrayCopyData(a, b);
	if (FAILED(r)) { SafeArrayDestroy(b); *o = NULL; }
	return r;
}
EXPORT HRESULT WINAPI SafeArrayRedim(SAFEARRAY *a, SAFEARRAYBOUND *b)
{
	if (!a || !b) return E_INVALIDARG;
	if (a->cLocks) return DISP_E_ARRAYISLOCKED;
	ULONG n = count(a);
	SAFEARRAYBOUND was = a->rgsabound[0];
	a->rgsabound[0] = *b;
	ULONG m = count(a);
	for (ULONG i = m; i < n; i++) element_clear(a, (BYTE *)a->pvData + (SIZE_T)i * a->cbElements);
	void *p = mem_grow(a->pvData, (SIZE_T)m * a->cbElements + 1);
	if (!p) { a->rgsabound[0] = was; return E_OUTOFMEMORY; }
	if (m > n) memset((BYTE *)p + (SIZE_T)n * a->cbElements, 0, (SIZE_T)(m - n) * a->cbElements);
	a->pvData = p;
	return S_OK;
}
EXPORT HRESULT WINAPI SafeArrayGetVartype(SAFEARRAY *a, VARTYPE *t)
{
	if (!a || !t) return E_INVALIDARG;
	if (a->fFeatures & FADF_HAVEVARTYPE) *t = (VARTYPE)((struct before *)a - 1)->vt;
	else if (a->fFeatures & FADF_BSTR) *t = VT_BSTR;
	else if (a->fFeatures & FADF_VARIANT) *t = VT_VARIANT;
	else if (a->fFeatures & FADF_DISPATCH) *t = VT_DISPATCH;
	else if (a->fFeatures & FADF_UNKNOWN) *t = VT_UNKNOWN;
	else return E_INVALIDARG;
	return S_OK;
}
EXPORT HRESULT WINAPI SafeArrayGetIID(SAFEARRAY *a, GUID *g) { if (!a || !g || !(a->fFeatures & FADF_HAVEIID)) return E_INVALIDARG; memcpy(g, (struct before *)a - 1, 16); return S_OK; }
EXPORT HRESULT WINAPI SafeArraySetIID(SAFEARRAY *a, REFGUID g) { if (!a || !g || !(a->fFeatures & FADF_HAVEIID)) return E_INVALIDARG; memcpy((struct before *)a - 1, g, 16); return S_OK; }
EXPORT HRESULT WINAPI SafeArrayGetRecordInfo(SAFEARRAY *a, IRecordInfo **o) { UNUSED(a); if (o) *o = NULL; return E_INVALIDARG; }
EXPORT HRESULT WINAPI SafeArraySetRecordInfo(SAFEARRAY *a, IRecordInfo *i) { UNUSED(a); UNUSED(i); return E_INVALIDARG; }
