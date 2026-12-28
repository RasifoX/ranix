/* SPDX-License-Identifier: EUPL-1.2 */
/* types.c: type libraries, properties and pictures: calls that have to be there and say that they cannot */
#include "oa.h"
#include <olectl.h>

EXPORT HRESULT WINAPI LoadTypeLib(const OLECHAR *n, ITypeLib **o) { UNUSED(n); if (o) *o = NULL; return TYPE_E_CANTLOADLIBRARY; }
EXPORT HRESULT WINAPI LoadTypeLibEx(LPCOLESTR n, REGKIND k, ITypeLib **o) { UNUSED(k); return LoadTypeLib(n, o); }
EXPORT HRESULT WINAPI LoadRegTypeLib(REFGUID g, WORD a, WORD b, LCID l, ITypeLib **o) { UNUSED(g); UNUSED(a); UNUSED(b); UNUSED(l); if (o) *o = NULL; return TYPE_E_LIBNOTREGISTERED; }
EXPORT HRESULT WINAPI QueryPathOfRegTypeLib(REFGUID g, USHORT a, USHORT b, LCID l, LPBSTR o) { UNUSED(g); UNUSED(a); UNUSED(b); UNUSED(l); if (o) *o = NULL; return TYPE_E_LIBNOTREGISTERED; }
EXPORT HRESULT WINAPI RegisterTypeLib(ITypeLib *t, OLECHAR *p, OLECHAR *h) { UNUSED(t); UNUSED(p); UNUSED(h); return TYPE_E_REGISTRYACCESS; }
EXPORT HRESULT WINAPI UnRegisterTypeLib(REFGUID g, WORD a, WORD b, LCID l, SYSKIND s) { UNUSED(g); UNUSED(a); UNUSED(b); UNUSED(l); UNUSED(s); return TYPE_E_LIBNOTREGISTERED; }
EXPORT HRESULT WINAPI RegisterTypeLibForUser(ITypeLib *t, OLECHAR *p, OLECHAR *h) { return RegisterTypeLib(t, p, h); }
EXPORT HRESULT WINAPI UnRegisterTypeLibForUser(REFGUID g, WORD a, WORD b, LCID l, SYSKIND s) { return UnRegisterTypeLib(g, a, b, l, s); }
EXPORT HRESULT WINAPI CreateTypeLib(SYSKIND s, const OLECHAR *n, ICreateTypeLib **o) { UNUSED(s); UNUSED(n); if (o) *o = NULL; return E_NOTIMPL; }
EXPORT HRESULT WINAPI CreateTypeLib2(SYSKIND s, LPCOLESTR n, ICreateTypeLib2 **o) { UNUSED(s); UNUSED(n); if (o) *o = NULL; return E_NOTIMPL; }
EXPORT ULONG WINAPI LHashValOfNameSys(SYSKIND s, LCID l, const OLECHAR *n) { ULONG h = 0; UNUSED(s); UNUSED(l); for (; n && *n; n++) h = h * 37 + (*n >= 'A' && *n <= 'Z' ? *n + 32u : *n); return h; }
EXPORT ULONG WINAPI LHashValOfNameSysA(SYSKIND s, LCID l, LPCSTR n) { ULONG h = 0; UNUSED(s); UNUSED(l); for (; n && *n; n++) h = h * 37 + (*n >= 'A' && *n <= 'Z' ? (BYTE)*n + 32u : (BYTE)*n); return h; }
EXPORT ULONG WINAPI OaBuildVersion(void) { return 639 << 16 | 0x5014; }

EXPORT HRESULT WINAPI DispGetIDsOfNames(ITypeInfo *t, LPOLESTR *n, UINT c, DISPID *d) { return t ? ITypeInfo_GetIDsOfNames(t, n, c, d) : E_INVALIDARG; }
EXPORT HRESULT WINAPI DispInvoke(void *self, ITypeInfo *t, DISPID d, WORD f, DISPPARAMS *p, VARIANT *r, EXCEPINFO *e, UINT *a) { return t ? ITypeInfo_Invoke(t, self, d, f, p, r, e, a) : E_INVALIDARG; }
EXPORT HRESULT WINAPI DispGetParam(DISPPARAMS *p, UINT at, VARTYPE t, VARIANT *o, UINT *bad)
{
	if (!p || !o) return E_INVALIDARG;
	UINT i = 0;
	for (; i < p->cNamedArgs; i++) if (p->rgdispidNamedArgs[i] == (DISPID)at) break;
	if (i == p->cNamedArgs) { if (at >= p->cArgs - p->cNamedArgs) return DISP_E_PARAMNOTFOUND; i = p->cArgs - 1 - at; }
	HRESULT r = VariantChangeType(o, &p->rgvarg[i], 0, t);
	if (FAILED(r) && bad) *bad = i;
	return r;
}
EXPORT HRESULT WINAPI CreateStdDispatch(IUnknown *u, void *p, ITypeInfo *t, IUnknown **o) { UNUSED(u); UNUSED(p); UNUSED(t); if (o) *o = NULL; return E_NOTIMPL; }
EXPORT HRESULT WINAPI CreateDispTypeInfo(INTERFACEDATA *d, LCID l, ITypeInfo **o) { UNUSED(d); UNUSED(l); if (o) *o = NULL; return E_NOTIMPL; }
#ifndef _WIN64
/* arguments are words on the stack; stdcall and cdecl differ only in who takes them off, and ebp does here. Floating point results are in st(0) */
UINT64 oa_call(void *f, const ULONG *v, UINT n);
double oa_call_d(void *f, const ULONG *v, UINT n) __asm__("_oa_call");
__asm__(".text\n.p2align 4\n.globl _oa_call\n_oa_call:\n"
	"pushl %ebp\nmovl %esp, %ebp\nmovl 12(%ebp), %edx\nmovl 16(%ebp), %ecx\n"
	"1: testl %ecx, %ecx\njz 2f\npushl -4(%edx,%ecx,4)\ndecl %ecx\njmp 1b\n"
	"2: call *8(%ebp)\nmovl %ebp, %esp\npopl %ebp\nret\n");
EXPORT HRESULT WINAPI DispCallFunc(void *p, ULONG_PTR off, CALLCONV cc, VARTYPE rt, UINT n, VARTYPE *vt, VARIANTARG **a, VARIANT *r)
{
	ULONG v[64];
	UINT k = 0;
	UINT64 out;
	if ((cc != CC_STDCALL && cc != CC_CDECL) || n > 15) return E_INVALIDARG;
	void *f = p ? *(void **)(*(BYTE **)p + off) : (void *)off;
	if (p) v[k++] = (ULONG)p;
	for (UINT i = 0; i < n; i++) {
		BOOL whole = vt[i] == VT_VARIANT || vt[i] == VT_DECIMAL;
		BOOL two = vt[i] == VT_R8 || vt[i] == VT_DATE || vt[i] == VT_CY || vt[i] == VT_I8 || vt[i] == VT_UI8;
		UINT size = whole ? 16 : two ? 8 : 4;
		memcpy(v + k, whole ? (void *)a[i] : (void *)&a[i]->ullVal, size);
		k += size / 4;
	}
	if (rt == VT_R4) { float d = (float)oa_call_d(f, v, k); out = 0; memcpy(&out, &d, 4); }
	else if (rt == VT_R8 || rt == VT_DATE) { double d = oa_call_d(f, v, k); memcpy(&out, &d, 8); }
	else out = oa_call(f, v, k);
	if (r) { VariantInit(r); r->vt = rt; if (rt != VT_EMPTY) r->ullVal = out; }
	return S_OK;
}
#else
/*
 * x64 has one calling convention: every argument is 8 bytes, and here the
 * first four go into the integer and the floating point registers alike, since
 * only the callee knows which it wants. At most 12 of them.
 */
UINT64 oa_call(void *f, const UINT64 *v, UINT n);
double oa_call_d(void *f, const UINT64 *v, UINT n) __asm__("oa_call");          /* the same, for results in the other register */
float oa_call_f(void *f, const UINT64 *v, UINT n) __asm__("oa_call");
__asm__(".text\n.p2align 4\n.globl oa_call\n.seh_proc oa_call\noa_call:\n"
	"pushq %rbp\n.seh_pushreg %rbp\nmovq %rsp, %rbp\n.seh_setframe %rbp, 0\nsubq $96, %rsp\n.seh_stackalloc 96\n.seh_endprologue\n"
	"movq %rcx, %rax\nmovq %rdx, %r10\nmovl %r8d, %r11d\n"
	"1: cmpl $4, %r11d\njbe 2f\ndecl %r11d\nmovq (%r10,%r11,8), %rcx\nmovq %rcx, (%rsp,%r11,8)\njmp 1b\n"
	"2: movsd (%r10), %xmm0\nmovsd 8(%r10), %xmm1\nmovsd 16(%r10), %xmm2\nmovsd 24(%r10), %xmm3\n"
	"movq (%r10), %rcx\nmovq 8(%r10), %rdx\nmovq 16(%r10), %r8\nmovq 24(%r10), %r9\n"
	"call *%rax\nmovq %rbp, %rsp\npopq %rbp\nret\n.seh_endproc\n");
EXPORT HRESULT WINAPI DispCallFunc(void *p, ULONG_PTR off, CALLCONV cc, VARTYPE rt, UINT n, VARTYPE *vt, VARIANTARG **a, VARIANT *r)
{
	UINT64 v[12] = { 0 }, out;
	UINT k = 0;
	UNUSED(cc);
	if (n > 11) return E_INVALIDARG;
	void *f = p ? *(void **)(*(BYTE **)p + off) : (void *)off;
	if (p) v[k++] = (UINT64)p;
	for (UINT i = 0; i < n; i++) v[k++] = vt[i] == VT_VARIANT ? (UINT64)a[i] : vt[i] == VT_DECIMAL ? (UINT64)&a[i]->decVal : a[i]->ullVal;
	if (rt == VT_R4) { float d = oa_call_f(f, v, k); out = 0; memcpy(&out, &d, 4); }
	else if (rt == VT_R8 || rt == VT_DATE) { double d = oa_call_d(f, v, k); memcpy(&out, &d, 8); }
	else out = oa_call(f, v, k);
	if (r) { VariantInit(r); r->vt = rt; if (rt != VT_EMPTY) r->ullVal = out; }
	return S_OK;
}
#endif
EXPORT HRESULT WINAPI RegisterActiveObject(IUnknown *u, REFCLSID c, DWORD f, DWORD *id) { UNUSED(u); UNUSED(c); UNUSED(f); if (id) *id = 1; return S_OK; }
EXPORT HRESULT WINAPI RevokeActiveObject(DWORD id, void *r) { UNUSED(id); UNUSED(r); return S_OK; }
EXPORT HRESULT WINAPI GetActiveObject(REFCLSID c, void *r, IUnknown **o) { UNUSED(c); UNUSED(r); if (o) *o = NULL; return MK_E_UNAVAILABLE; }
EXPORT HRESULT WINAPI GetRecordInfoFromTypeInfo(ITypeInfo *t, IRecordInfo **o) { UNUSED(t); if (o) *o = NULL; return E_NOTIMPL; }
EXPORT HRESULT WINAPI GetRecordInfoFromGuids(REFGUID g, ULONG a, ULONG b, LCID l, REFGUID t, IRecordInfo **o) { UNUSED(g); UNUSED(a); UNUSED(b); UNUSED(l); UNUSED(t); if (o) *o = NULL; return TYPE_E_LIBNOTREGISTERED; }

/* ---- olepro32: controls and their property pages ------------------------------------------------------------------------------- */

EXPORT HRESULT WINAPI OleCreatePropertyFrame(HWND h, UINT x, UINT y, LPCOLESTR n, ULONG c, LPUNKNOWN *u, ULONG p, LPCLSID g, LCID l, DWORD r, LPVOID v) { UNUSED(h); UNUSED(x); UNUSED(y); UNUSED(n); UNUSED(c); UNUSED(u); UNUSED(p); UNUSED(g); UNUSED(l); UNUSED(r); UNUSED(v); return E_NOTIMPL; }
EXPORT HRESULT WINAPI OleCreatePropertyFrameIndirect(LPOCPFIPARAMS p) { UNUSED(p); return E_NOTIMPL; }
EXPORT HRESULT WINAPI OleCreatePictureIndirect(LPPICTDESC d, REFIID i, WINBOOL own, LPVOID *o) { UNUSED(d); UNUSED(i); UNUSED(own); if (o) *o = NULL; return E_NOTIMPL; }
EXPORT HRESULT WINAPI OleCreateFontIndirect(LPFONTDESC d, REFIID i, LPVOID *o) { UNUSED(d); UNUSED(i); if (o) *o = NULL; return E_NOTIMPL; }
EXPORT HRESULT WINAPI OleLoadPicture(LPSTREAM s, LONG n, WINBOOL r, REFIID i, LPVOID *o) { UNUSED(s); UNUSED(n); UNUSED(r); UNUSED(i); if (o) *o = NULL; return E_NOTIMPL; }
EXPORT HRESULT WINAPI OleLoadPictureEx(LPSTREAM s, LONG n, WINBOOL r, REFIID i, DWORD x, DWORD y, DWORD f, LPVOID *o) { UNUSED(x); UNUSED(y); UNUSED(f); return OleLoadPicture(s, n, r, i, o); }
EXPORT HRESULT WINAPI OleLoadPicturePath(LPOLESTR p, LPUNKNOWN u, DWORD r, OLE_COLOR c, REFIID i, LPVOID *o) { UNUSED(p); UNUSED(u); UNUSED(r); UNUSED(c); UNUSED(i); if (o) *o = NULL; return E_NOTIMPL; }
EXPORT HRESULT WINAPI OleTranslateColor(OLE_COLOR c, HPALETTE p, COLORREF *o)
{
	DWORD (WINAPI *sys)(int) = (void *)GetProcAddress(LoadLibraryW(L"user32.dll"), "GetSysColor");
	COLORREF v;
	UNUSED(p);
	if (c >> 24 == 0x80) { if ((c & 0xffffff) > 30) return E_INVALIDARG; v = sys ? sys((int)(c & 0xff)) : 0; } else if (c >> 24 > 2) return E_INVALIDARG; else v = c;
	if (o) *o = v;
	return S_OK;
}
EXPORT HCURSOR WINAPI OleIconToCursor(HINSTANCE h, HICON i) { HCURSOR (WINAPI *f)(HICON) = (void *)GetProcAddress(LoadLibraryW(L"user32.dll"), "CopyIcon"); UNUSED(h); return f ? f(i) : NULL; }
EXPORT HRESULT WINAPI DllGetClassObject(REFCLSID c, REFIID i, LPVOID *o) { UNUSED(c); UNUSED(i); if (o) *o = NULL; return CLASS_E_CLASSNOTAVAILABLE; }
EXPORT HRESULT WINAPI DllCanUnloadNow(void) { return S_FALSE; }
