/* SPDX-License-Identifier: EUPL-1.2 */
/* u128.h: the product of two 64-bit numbers: the lower half is returned, the upper one in *hi */
#ifndef RANIX_WIN_U128_H
#define RANIX_WIN_U128_H

INLINE ULONG64 mul64(ULONG64 a, ULONG64 b, ULONG64 *hi)
{
#ifdef __SIZEOF_INT128__
	unsigned __int128 p = (unsigned __int128)a * b;
	*hi = p >> 64;
	return (ULONG64)p;
#else
	ULONG64 a0 = (ULONG)a, a1 = a >> 32, b0 = (ULONG)b, b1 = b >> 32, low = a0 * b0, x = a1 * b0 + (low >> 32), y = a0 * b1 + (ULONG)x;
	*hi = a1 * b1 + (x >> 32) + (y >> 32);
	return y << 32 | (ULONG)low;
#endif
}

#endif
