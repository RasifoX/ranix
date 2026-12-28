/* SPDX-License-Identifier: EUPL-1.2 */
/* dec.c: DECIMAL (96 bits, a power of ten and a sign) to other types, without a way through double */
#include "oa.h"

/* v = v * 10 + add; FALSE if it leaves the 96 bits */
static BOOL times10(ULONG v[3], ULONG add)
{
	ULONG64 c = add;
	for (int i = 0; i < 3; i++) { c += (ULONG64)v[i] * 10; v[i] = (ULONG)c; c >>= 32; }
	return !c;
}

/* v = v / 10, and what is left over */
static ULONG over10(ULONG v[3])
{
	ULONG64 r = 0;
	for (int i = 2; i >= 0; i--) { r = r << 32 | v[i]; v[i] = (ULONG)(r / 10); r %= 10; }
	return (ULONG)r;
}

/* a currency counts ten-thousandths in 64 bits; a half goes to the even neighbour */
EXPORT HRESULT WINAPI VarCyFromDec(DECIMAL *d, CY *out)
{
	if (!d || !out || d->scale > 28 || (d->sign & ~DECIMAL_NEG)) return E_INVALIDARG;
	ULONG v[3] = { d->Lo32, d->Mid32, d->Hi32 }, digit = 0;
	BOOL more = FALSE;
	int n = d->scale;
	for (; n < 4; n++) if (!times10(v, 0)) return DISP_E_OVERFLOW;
	for (; n > 4; n--) { more |= digit != 0; digit = over10(v); }
	if (digit > 5 || (digit == 5 && (more || (v[0] & 1)))) for (int i = 0; i < 3 && !++v[i]; i++) ;
	ULONG64 r = (ULONG64)v[1] << 32 | v[0];
	if (v[2] || r > 0x7fffffffffffffffull + !!d->sign) return DISP_E_OVERFLOW;
	out->int64 = d->sign ? (LONG64)(0 - r) : (LONG64)r;
	return S_OK;
}
