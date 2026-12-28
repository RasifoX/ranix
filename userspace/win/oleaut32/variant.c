/* SPDX-License-Identifier: EUPL-1.2 */
/* variant.c: values that carry their type, from one type to another; dates */
#include "oa.h"

#ifdef _WIN64
#define C_PREFIX ""
#else
#define C_PREFIX "_"
#endif
/* that of the C runtime: mingw's header would put its own in place of it */
extern double (__cdecl *text_double)(const WCHAR *, WCHAR **) __asm__("__imp_" C_PREFIX "wcstod");
__declspec(dllimport) double __cdecl floor(double);
__declspec(dllimport) int __cdecl sprintf(char *, const char *, ...);

EXPORT void WINAPI VariantInit(VARIANTARG *v) { v->vt = VT_EMPTY; v->wReserved1 = v->wReserved2 = v->wReserved3 = 0; }
EXPORT HRESULT WINAPI VariantClear(VARIANTARG *v)
{
	if (!v) return E_INVALIDARG;
	VARTYPE t = v->vt;
	HRESULT r = S_OK;
	if (t & VT_BYREF) ;
	else if (t & VT_ARRAY) r = v->parray ? SafeArrayDestroy(v->parray) : S_OK;
	else if (t == VT_BSTR) SysFreeString(v->bstrVal);
	else if (t == VT_UNKNOWN || t == VT_DISPATCH) { if (v->punkVal) IUnknown_Release(v->punkVal); }
	else if (t == VT_RECORD) { if (v->pRecInfo) { IRecordInfo_RecordDestroy(v->pRecInfo, v->pvRecord); IRecordInfo_Release(v->pRecInfo); } }
	if (FAILED(r)) return r;
	memset(v, 0, sizeof *v);
	return S_OK;
}
EXPORT HRESULT WINAPI VariantCopy(VARIANTARG *d, VARIANTARG *s)
{
	HRESULT r = S_OK;
	VARIANT t;
	if (!d || !s) return E_INVALIDARG;
	if (d == s) return S_OK;
	t = *s;
	if (!(s->vt & VT_BYREF)) {
		if (s->vt & VT_ARRAY) r = SafeArrayCopy(s->parray, &t.parray);
		else if (s->vt == VT_BSTR) { t.bstrVal = s->bstrVal ? SysAllocStringByteLen((LPCSTR)s->bstrVal, SysStringByteLen(s->bstrVal)) : NULL; if (s->bstrVal && !t.bstrVal) r = E_OUTOFMEMORY; }
		else if ((s->vt == VT_UNKNOWN || s->vt == VT_DISPATCH) && s->punkVal) IUnknown_AddRef(s->punkVal);
	}
	if (FAILED(r)) return r;
	r = VariantClear(d);
	if (SUCCEEDED(r)) *d = t; else VariantClear(&t);
	return r;
}
EXPORT HRESULT WINAPI VariantCopyInd(VARIANT *d, VARIANTARG *s)
{
	VARIANT t;
	if (!d || !s) return E_INVALIDARG;
	if (!(s->vt & VT_BYREF)) return VariantCopy(d, s);
	VARTYPE k = s->vt & (VARTYPE)~VT_BYREF;
	if (!s->byref) return E_INVALIDARG;
	if (k == VT_VARIANT) { VARIANT *p = s->pvarVal; return p->vt == (VT_VARIANT | VT_BYREF) ? E_INVALIDARG : VariantCopyInd(d, p); }
	memset(&t, 0, sizeof t);
	if (k & VT_ARRAY) t.parray = *s->pparray;
	else if (k == VT_DECIMAL) t.decVal = *s->pdecVal;
	else memcpy(&t.llVal, s->byref, size_of(k));
	t.vt = k;
	return VariantCopy(d, &t);
}

/* ---- numbers ---------------------------------------------------------------------------------------------------------------- */

static double dec_double(const DECIMAL *d)
{
	double v = (double)d->Hi32 * 18446744073709551616.0 + (double)d->Lo64;
	for (int i = 0; i < d->scale; i++) v /= 10;
	return d->sign & DECIMAL_NEG ? -v : v;
}
static BOOL text_number(const WCHAR *s, double *o)
{
	WCHAR *e;
	if (!s) return FALSE;
	while (*s == ' ') s++;
	if (!*s) return FALSE;
	if (s[0] == '&' && (s[1] | 32) == 'h') { ULONGLONG v = 0; for (s += 2; *s; s++) { int d = *s >= '0' && *s <= '9' ? *s - '0' : (*s | 32) >= 'a' && (*s | 32) <= 'f' ? (*s | 32) - 'a' + 10 : -1; if (d < 0) return FALSE; v = v * 16 + (unsigned)d; } *o = (double)(LONG)v; return TRUE; }
	*o = text_double(s, &e);
	while (*e == ' ') e++;
	return !*e;
}
/* as a number: whole when it was one */
static HRESULT number(const VARIANT *v, LCID l, double *d, LONGLONG *i, BOOL *whole)
{
	*whole = TRUE;
	*i = 0;
	switch (v->vt) {
	case VT_EMPTY: break;
	case VT_NULL: return DISP_E_TYPEMISMATCH;
	case VT_I1: *i = v->cVal; break;
	case VT_UI1: *i = v->bVal; break;
	case VT_I2: *i = v->iVal; break;
	case VT_UI2: *i = v->uiVal; break;
	case VT_I4: case VT_INT: case VT_ERROR: case VT_HRESULT: *i = v->lVal; break;
	case VT_UI4: case VT_UINT: *i = v->ulVal; break;
	case VT_I8: *i = v->llVal; break;
	case VT_UI8: *i = v->llVal; if (v->llVal < 0) { *d = (double)v->ullVal; *whole = FALSE; return S_OK; } break;
	case VT_BOOL: *i = v->boolVal ? -1 : 0; break;
	case VT_R4: *d = v->fltVal; *whole = FALSE; return S_OK;
	case VT_R8: case VT_DATE: *d = v->dblVal; *whole = FALSE; return S_OK;
	case VT_CY: *d = (double)v->cyVal.int64 / 10000; *whole = FALSE; return S_OK;
	case VT_DECIMAL: *d = dec_double(&v->decVal); *whole = FALSE; return S_OK;
	case VT_BSTR: {
		DATE t;
		*whole = FALSE;
		if (text_number(v->bstrVal, d)) return S_OK;
		if (v->bstrVal && !_wcsicmp(v->bstrVal, L"True")) { *d = -1; return S_OK; }
		if (v->bstrVal && !_wcsicmp(v->bstrVal, L"False")) { *d = 0; return S_OK; }
		if (SUCCEEDED(VarDateFromStr(v->bstrVal, l, 0, &t))) { *d = t; return S_OK; }
		return DISP_E_TYPEMISMATCH;
	}
	case VT_DISPATCH: {
		VARIANT r;
		DISPPARAMS p = { NULL, NULL, 0, 0 };
		if (!v->pdispVal) return DISP_E_TYPEMISMATCH;
		VariantInit(&r);
		if (FAILED(IDispatch_Invoke(v->pdispVal, DISPID_VALUE, &IID_NULL, l, DISPATCH_PROPERTYGET, &p, &r, NULL, NULL))) return DISP_E_TYPEMISMATCH;
		HRESULT h = r.vt == VT_DISPATCH ? DISP_E_TYPEMISMATCH : number(&r, l, d, i, whole);
		VariantClear(&r);
		return h;
	}
	default: return DISP_E_TYPEMISMATCH;
	}
	*d = (double)*i;
	return S_OK;
}
/* to the nearest whole number, halves to the even one */
static LONGLONG nearest(double d) { double f = floor(d), r = d - f; LONGLONG n = (LONGLONG)f; if (r > 0.5 || (r == 0.5 && n & 1)) n++; return n; }

static BSTR text_of(const VARIANT *v, LCID l, USHORT flags)
{
	char b[400];
	WCHAR w[400];
	switch (v->vt) {
	case VT_EMPTY: return SysAllocString(L"");
	case VT_BSTR: return SysAllocStringLen(v->bstrVal ? v->bstrVal : L"", SysStringLen(v->bstrVal));
	case VT_BOOL: return SysAllocString(flags & VARIANT_ALPHABOOL ? v->boolVal ? L"True" : L"False" : v->boolVal ? L"-1" : L"0");
	case VT_R4: sprintf(b, "%.7G", (double)v->fltVal); break;
	case VT_R8: sprintf(b, "%.15G", v->dblVal); break;
	case VT_CY: { LONGLONG k = v->cyVal.int64; unsigned long long a = k < 0 ? 0 - (unsigned long long)k : (unsigned long long)k; sprintf(b, "%s%I64u.%04u", k < 0 ? "-" : "", a / 10000, (unsigned)(a % 10000)); char *e = b + strlen(b) - 1; while (*e == '0') *e-- = 0; if (*e == '.') *e = 0; break; }
	case VT_DECIMAL: sprintf(b, "%.15G", dec_double(&v->decVal)); break;
	case VT_DATE: { BSTR s = NULL; return SUCCEEDED(VarBstrFromDate(v->date, l, 0, &s)) ? s : NULL; }
	case VT_UI8: sprintf(b, "%I64u", v->ullVal); break;
	default: { double d; LONGLONG i; BOOL whole; if (FAILED(number(v, l, &d, &i, &whole))) return NULL; if (whole) sprintf(b, "%I64d", i); else sprintf(b, "%.15G", d); }
	}
	int n = MultiByteToWideChar(CP_ACP, 0, b, -1, w, COUNT(w));
	return n ? SysAllocString(w) : NULL;
}

EXPORT HRESULT WINAPI VariantChangeTypeEx(VARIANTARG *d, VARIANTARG *s, LCID l, USHORT flags, VARTYPE t)
{
	VARIANT v, o;
	double x = 0;
	LONGLONG i = 0;
	BOOL whole = TRUE;
	HRESULT r;
	if (!d || !s) return E_INVALIDARG;
	VariantInit(&v);
	r = VariantCopyInd(&v, s);
	if (FAILED(r)) return r;
	if (v.vt == t) { VariantClear(d); *d = v; return S_OK; }
	memset(&o, 0, sizeof o);
	o.vt = t;
	if (v.vt & VT_ARRAY || t & (VT_ARRAY | VT_BYREF)) r = DISP_E_TYPEMISMATCH;
	else if (t == VT_BSTR) { if (v.vt == VT_NULL || v.vt == VT_UNKNOWN) r = DISP_E_TYPEMISMATCH; else if (!(o.bstrVal = text_of(&v, l, flags))) r = DISP_E_TYPEMISMATCH; }
	else if (t == VT_EMPTY || t == VT_NULL) r = v.vt == VT_EMPTY && t == VT_NULL ? S_OK : DISP_E_TYPEMISMATCH;
	else if (t == VT_UNKNOWN || t == VT_DISPATCH) r = (v.vt == VT_UNKNOWN || v.vt == VT_DISPATCH) && v.punkVal ? IUnknown_QueryInterface(v.punkVal, t == VT_UNKNOWN ? &IID_IUnknown : &IID_IDispatch, (void **)&o.punkVal) : DISP_E_TYPEMISMATCH;
	else if (SUCCEEDED(r = number(&v, l, &x, &i, &whole))) {
		LONGLONG k = whole ? i : x >= -9.3e18 && x <= 9.3e18 ? nearest(x) : 0;
		if (!whole && t != VT_R4 && t != VT_R8 && t != VT_DATE && t != VT_CY && t != VT_DECIMAL && t != VT_BOOL && t != VT_UI8 && (x < -9.2233720368547758e18 || x > 9.2233720368547758e18)) r = DISP_E_OVERFLOW;
		else switch (t) {
#define WHOLE(vt_, field, lo, hi) case vt_: if (k < (lo) || k > (hi)) r = DISP_E_OVERFLOW; else o.field = (__typeof__(o.field))k; break
		WHOLE(VT_I1, cVal, -128, 127);
		WHOLE(VT_UI1, bVal, 0, 255);
		WHOLE(VT_I2, iVal, -32768, 32767);
		WHOLE(VT_UI2, uiVal, 0, 65535);
		WHOLE(VT_I4, lVal, -2147483648LL, 2147483647LL);
		WHOLE(VT_INT, intVal, -2147483648LL, 2147483647LL);
		WHOLE(VT_ERROR, scode, -2147483648LL, 2147483647LL);
		WHOLE(VT_UI4, ulVal, 0, 4294967295LL);
		WHOLE(VT_UINT, uintVal, 0, 4294967295LL);
		case VT_I8: o.llVal = k; break;
		case VT_UI8: if (whole ? i < 0 && v.vt != VT_UI8 : x < 0 || x >= 18446744073709551616.0) r = DISP_E_OVERFLOW; else o.ullVal = whole ? (ULONGLONG)i : (ULONGLONG)x; break;
		case VT_BOOL: o.boolVal = (whole ? i != 0 : x != 0) ? VARIANT_TRUE : VARIANT_FALSE; break;
		case VT_R4: if (x > 3.4028235e38 || x < -3.4028235e38) r = DISP_E_OVERFLOW; else o.fltVal = (float)x; break;
		case VT_R8: o.dblVal = x; break;
		case VT_DATE: o.date = x; break;
		case VT_CY: o.cyVal.int64 = whole ? i * 10000 : nearest(x * 10000); break;
		case VT_DECIMAL: {
			double a = x < 0 ? -x : x;
			int scale = 0;
			while (!whole && scale < 14 && a < 1e14 && a != floor(a)) { a *= 10; scale++; }
			memset(&o.decVal, 0, sizeof o.decVal);
			o.vt = VT_DECIMAL;
			o.decVal.sign = x < 0 ? DECIMAL_NEG : 0;
			o.decVal.scale = (BYTE)scale;
			o.decVal.Lo64 = whole ? (ULONGLONG)(i < 0 ? -i : i) : (ULONGLONG)(a + 0.5);
			break;
		}
		default: r = DISP_E_BADVARTYPE;
		}
	}
	VariantClear(&v);
	if (FAILED(r)) return r;
	r = VariantClear(d);
	if (SUCCEEDED(r)) *d = o;
	return r;
}
EXPORT HRESULT WINAPI VariantChangeType(VARIANTARG *d, VARIANTARG *s, USHORT f, VARTYPE t) { return VariantChangeTypeEx(d, s, LOCALE_USER_DEFAULT, f, t); }

/* the many little ones: from one type to one other */
static HRESULT conv(VARIANT *v, VARTYPE t, void *o, LCID l, ULONG f) { HRESULT r = VariantChangeTypeEx(v, v, l, (USHORT)f, t); if (SUCCEEDED(r)) memcpy(o, &v->llVal, size_of(t)); return r; }
#define FROM(name, outtype, t, intype, vt_, field) EXPORT HRESULT WINAPI name(intype i, outtype *o) { VARIANT v; memset(&v, 0, sizeof v); v.vt = vt_; v.field = i; return conv(&v, t, o, LOCALE_USER_DEFAULT, 0); }
#define FROMSTR(name, outtype, t) EXPORT HRESULT WINAPI name(OLECHAR *s, LCID l, ULONG f, outtype *o) { VARIANT v; memset(&v, 0, sizeof v); if (!s) return DISP_E_TYPEMISMATCH; v.vt = VT_BSTR; v.bstrVal = SysAllocString(s); HRESULT r = conv(&v, t, o, l, f); VariantClear(&v); return r; }
#define TOSTR(name, intype, vt_, field) EXPORT HRESULT WINAPI name(intype i, LCID l, ULONG f, BSTR *o) { VARIANT v; memset(&v, 0, sizeof v); v.vt = vt_; v.field = i; *o = text_of(&v, l, (USHORT)f); return *o ? S_OK : E_OUTOFMEMORY; }
FROM(VarI4FromR8, LONG, VT_I4, DOUBLE, VT_R8, dblVal)
FROM(VarI4FromR4, LONG, VT_I4, FLOAT, VT_R4, fltVal)
FROM(VarI4FromI2, LONG, VT_I4, SHORT, VT_I2, iVal)
FROM(VarI4FromUI1, LONG, VT_I4, BYTE, VT_UI1, bVal)
FROM(VarI4FromBool, LONG, VT_I4, VARIANT_BOOL, VT_BOOL, boolVal)
FROM(VarI2FromI4, SHORT, VT_I2, LONG, VT_I4, lVal)
FROM(VarI2FromR8, SHORT, VT_I2, DOUBLE, VT_R8, dblVal)
FROM(VarUI1FromI4, BYTE, VT_UI1, LONG, VT_I4, lVal)
FROM(VarUI1FromR8, BYTE, VT_UI1, DOUBLE, VT_R8, dblVal)
FROM(VarUI4FromR8, ULONG, VT_UI4, DOUBLE, VT_R8, dblVal)
FROM(VarUI4FromI4, ULONG, VT_UI4, LONG, VT_I4, lVal)
FROM(VarR8FromI4, DOUBLE, VT_R8, LONG, VT_I4, lVal)
FROM(VarR8FromR4, DOUBLE, VT_R8, FLOAT, VT_R4, fltVal)
FROM(VarR8FromCy, DOUBLE, VT_R8, CY, VT_CY, cyVal)
FROM(VarR4FromR8, FLOAT, VT_R4, DOUBLE, VT_R8, dblVal)
FROM(VarBoolFromI4, VARIANT_BOOL, VT_BOOL, LONG, VT_I4, lVal)
FROM(VarBoolFromR8, VARIANT_BOOL, VT_BOOL, DOUBLE, VT_R8, dblVal)
FROM(VarCyFromR8, CY, VT_CY, DOUBLE, VT_R8, dblVal)
FROM(VarCyFromI4, CY, VT_CY, LONG, VT_I4, lVal)
FROMSTR(VarI4FromStr, LONG, VT_I4)
FROMSTR(VarI2FromStr, SHORT, VT_I2)
FROMSTR(VarI8FromStr, LONG64, VT_I8)
FROMSTR(VarUI1FromStr, BYTE, VT_UI1)
FROMSTR(VarUI2FromStr, USHORT, VT_UI2)
FROMSTR(VarUI4FromStr, ULONG, VT_UI4)
FROMSTR(VarUI8FromStr, ULONG64, VT_UI8)
FROMSTR(VarR4FromStr, FLOAT, VT_R4)
FROMSTR(VarR8FromStr, DOUBLE, VT_R8)
FROMSTR(VarBoolFromStr, VARIANT_BOOL, VT_BOOL)
FROMSTR(VarCyFromStr, CY, VT_CY)
TOSTR(VarBstrFromI4, LONG, VT_I4, lVal)
TOSTR(VarBstrFromI2, SHORT, VT_I2, iVal)
TOSTR(VarBstrFromI8, LONG64, VT_I8, llVal)
TOSTR(VarBstrFromUI1, BYTE, VT_UI1, bVal)
TOSTR(VarBstrFromUI4, ULONG, VT_UI4, ulVal)
TOSTR(VarBstrFromUI8, ULONG64, VT_UI8, ullVal)
TOSTR(VarBstrFromR4, FLOAT, VT_R4, fltVal)
TOSTR(VarBstrFromR8, DOUBLE, VT_R8, dblVal)
TOSTR(VarBstrFromCy, CY, VT_CY, cyVal)
TOSTR(VarBstrFromBool, VARIANT_BOOL, VT_BOOL, boolVal)

/* ---- dates: days since 30 December 1899; before that the time of day counts forward -------------------------------------- */

static LONGLONG day_number(int y, int m, int d) { y -= m <= 2; LONGLONG e = (y >= 0 ? y : y - 399) / 400; unsigned o = (unsigned)(y - e * 400), n = (153u * (unsigned)(m + (m > 2 ? -3 : 9)) + 2) / 5 + (unsigned)d - 1; return e * 146097 + o * 365 + o / 4 - o / 100 + n; }
EXPORT INT WINAPI SystemTimeToVariantTime(LPSYSTEMTIME s, DOUBLE *o)
{
	if (!s || !o || s->wMonth < 1 || s->wMonth > 12 || s->wDay < 1 || s->wDay > 31 || s->wYear < 100 || s->wYear > 9999) return FALSE;
	double d = (double)(day_number(s->wYear, s->wMonth, s->wDay) - day_number(1899, 12, 30)), t = (s->wHour * 3600.0 + s->wMinute * 60.0 + s->wSecond) / 86400;
	*o = d < 0 ? d - t : d + t;
	return TRUE;
}
EXPORT INT WINAPI VariantTimeToSystemTime(DOUBLE v, LPSYSTEMTIME s)
{
	if (v < -657435.0 || v >= 2958466.0) return FALSE;
	double f = v < 0 ? -floor(-v) : floor(v), t = v < 0 ? f - v : v - f;
	LONGLONG z = (LONGLONG)f + day_number(1899, 12, 30), sec = (LONGLONG)(t * 86400 + 0.5);
	if (sec >= 86400) { sec -= 86400; z++; }
	LONGLONG e = (z >= 0 ? z : z - 146096) / 146097;
	unsigned doe = (unsigned)(z - e * 146097), yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153, m = mp < 10 ? mp + 3 : mp - 9;
	memset(s, 0, sizeof *s);
	s->wDay = (WORD)(doy - (153 * mp + 2) / 5 + 1);
	s->wMonth = (WORD)m;
	s->wYear = (WORD)((LONGLONG)yoe + e * 400 + (m <= 2));
	s->wDayOfWeek = (WORD)((((z + 3) % 7) + 7) % 7);        /* day 0 was a Wednesday */
	s->wHour = (WORD)(sec / 3600);
	s->wMinute = (WORD)(sec / 60 % 60);
	s->wSecond = (WORD)(sec % 60);
	return TRUE;
}
EXPORT INT WINAPI DosDateTimeToVariantTime(USHORT d, USHORT t, DOUBLE *o) { SYSTEMTIME s = { (WORD)((d >> 9) + 1980), (d >> 5) & 15, 0, d & 31, t >> 11, (t >> 5) & 63, (WORD)((t & 31) * 2), 0 }; return SystemTimeToVariantTime(&s, o); }
EXPORT INT WINAPI VariantTimeToDosDateTime(DOUBLE v, USHORT *d, USHORT *t) { SYSTEMTIME s; if (!VariantTimeToSystemTime(v, &s) || s.wYear < 1980 || s.wYear > 2099) return FALSE; *d = (USHORT)((s.wYear - 1980) << 9 | s.wMonth << 5 | s.wDay); *t = (USHORT)(s.wHour << 11 | s.wMinute << 5 | s.wSecond / 2); return TRUE; }
EXPORT HRESULT WINAPI VarDateFromUdate(UDATE *u, ULONG f, DATE *o) { UNUSED(f); return u && SystemTimeToVariantTime(&u->st, o) ? S_OK : E_INVALIDARG; }
EXPORT HRESULT WINAPI VarUdateFromDate(DATE d, ULONG f, UDATE *u) { UNUSED(f); if (!u || !VariantTimeToSystemTime(d, &u->st)) return E_INVALIDARG; u->wDayOfYear = (USHORT)(day_number(u->st.wYear, u->st.wMonth, u->st.wDay) - day_number(u->st.wYear, 1, 1) + 1); return S_OK; }
EXPORT HRESULT WINAPI VarBstrFromDate(DATE d, LCID l, ULONG f, BSTR *o)
{
	SYSTEMTIME s;
	WCHAR a[80] = { 0 }, b[80] = { 0 };
	if (!o) return E_INVALIDARG;
	*o = NULL;
	if (!VariantTimeToSystemTime(d, &s)) return E_INVALIDARG;
	double t = d < 0 ? -d - floor(-d) : d - floor(d);
	if (!(f & VAR_TIMEVALUEONLY) && (floor(d) != 0 || t == 0)) GetDateFormatW(l, DATE_SHORTDATE, &s, NULL, a, 78);
	if (!(f & VAR_DATEVALUEONLY) && t > 0) GetTimeFormatW(l, 0, &s, NULL, b, 78);
	WCHAR r[164];
	wcs_copy(r, a, 80);
	if (*a && *b) wcscat(r, L" ");
	wcscat(r, b);
	*o = SysAllocString(r);
	return *o ? S_OK : E_OUTOFMEMORY;
}
/* "2024-05-17", "5/17/2024 3:04 PM", "17.05.2024 15:04:05", "15:04" */
EXPORT HRESULT WINAPI VarDateFromStr(OLECHAR *t, LCID l, ULONG f, DATE *o)
{
	int n[6], k = 0, date = 0;
	WCHAR order[4] = L"0", sep[6] = { 0 };
	SYSTEMTIME s = { 1899, 12, 0, 30, 0, 0, 0, 0 };
	BOOL pm = FALSE, am = FALSE;
	UNUSED(f);
	if (!t || !o) return DISP_E_TYPEMISMATCH;
	for (; *t; ) {
		if (*t >= '0' && *t <= '9') { if (k == 6) return DISP_E_TYPEMISMATCH; for (n[k] = 0; *t >= '0' && *t <= '9'; t++) n[k] = min(n[k] * 10 + *t - '0', 100000); sep[k++] = *t; continue; }
		if (!_wcsnicmp(t, L"pm", 2)) { pm = TRUE; t += 2; } else if (!_wcsnicmp(t, L"am", 2)) { am = TRUE; t += 2; }
		else if (wcschr(L" /-.:,T", *t)) t++;
		else return DISP_E_TYPEMISMATCH;
	}
	if (k < 2) return DISP_E_TYPEMISMATCH;
	if (sep[0] != ':') {
		if (k < 3) return DISP_E_TYPEMISMATCH;
		GetLocaleInfoW(l, LOCALE_IDATE, order, COUNT(order));
		int y = n[0] > 31 ? 0 : *order == '2' ? 0 : 2, m = y == 0 ? 1 : *order == '1' ? 1 : 0, d = y == 0 ? 2 : m == 1 ? 0 : 1;
		if (n[m] > 12 && n[d] <= 12) { int x = m; m = d; d = x; }
		s.wYear = (WORD)(n[y] < 30 ? n[y] + 2000 : n[y] < 100 ? n[y] + 1900 : n[y]);
		s.wMonth = (WORD)n[m];
		s.wDay = (WORD)n[d];
		date = 3;
	}
	if (k > date) s.wHour = (WORD)n[date];
	if (k > date + 1) s.wMinute = (WORD)n[date + 1];
	if (k > date + 2) s.wSecond = (WORD)n[date + 2];
	if (pm && s.wHour < 12) s.wHour += 12; else if (am && s.wHour == 12) s.wHour = 0;
	if (s.wHour > 23 || s.wMinute > 59 || s.wSecond > 59) return DISP_E_TYPEMISMATCH;
	return SystemTimeToVariantTime(&s, o) ? S_OK : DISP_E_TYPEMISMATCH;
}
EXPORT HRESULT WINAPI VarCmp(LPVARIANT a, LPVARIANT b, LCID l, ULONG f)
{
	double x, y;
	LONGLONG i, k;
	BOOL p, q;
	if (!a || !b) return E_INVALIDARG;
	if (a->vt == VT_NULL || b->vt == VT_NULL) return VARCMP_NULL;
	if (a->vt == VT_BSTR && b->vt == VT_BSTR) return VarBstrCmp(a->bstrVal, b->bstrVal, l, f);
	HRESULT r = number(a, l, &x, &i, &p);
	if (SUCCEEDED(r)) r = number(b, l, &y, &k, &q);
	if (FAILED(r)) return r;
	if (p && q) return i < k ? VARCMP_LT : i > k ? VARCMP_GT : VARCMP_EQ;
	return x < y ? VARCMP_LT : x > y ? VARCMP_GT : VARCMP_EQ;
}
