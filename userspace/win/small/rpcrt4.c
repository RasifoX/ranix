/* SPDX-License-Identifier: EUPL-1.2 */
/* rpcrt4.dll: UUIDs. Remote calls are not here. */
#include "small.h"
#include <rpc.h>

EXPORT RPC_STATUS RPC_ENTRY UuidCreate(UUID *u)
{
	if (!RtxRandom(u, sizeof *u)) return RPC_S_UUID_NO_ADDRESS;
	u->Data3 = (u->Data3 & 0xfff) | 0x4000;
	u->Data4[0] = (u->Data4[0] & 0x3f) | 0x80;
	return RPC_S_OK;
}
/* version 1: the time and a random node. The hardware address is not given away, so it is unique on this computer only */
EXPORT RPC_STATUS RPC_ENTRY UuidCreateSequential(UUID *u)
{
	static SRWLOCK lock = SRWLOCK_INIT;
	static ULONG64 last;
	static BYTE node[8];
	FILETIME f;
	GetSystemTimePreciseAsFileTime(&f);
	ULONG64 t = ((ULONG64)f.dwHighDateTime << 32 | f.dwLowDateTime) + 0x146bf33e42c000ull;          /* from 1582 on */
	AcquireSRWLockExclusive(&lock);
	BOOLEAN ok = node[2] & 1 || RtxRandom(node, sizeof node);
	node[2] |= 1;                                           /* no hardware has such an address */
	if (t <= last) t = last + 1;
	last = t;
	u->Data1 = (ULONG)t;
	u->Data2 = (WORD)(t >> 32);
	u->Data3 = (WORD)((t >> 48 & 0xfff) | 0x1000);
	memcpy(u->Data4, node, 8);
	ReleaseSRWLockExclusive(&lock);
	u->Data4[0] = (u->Data4[0] & 0x3f) | 0x80;
	return ok ? RPC_S_UUID_LOCAL_ONLY : RPC_S_UUID_NO_ADDRESS;
}
EXPORT RPC_STATUS RPC_ENTRY UuidFromStringW(RPC_WSTR s, UUID *u)
{
	const WCHAR *p = (const WCHAR *)s;
	BYTE b[16];
	if (!p) return UuidCreateNil(u);
	for (int i = 0, k = 0; i < 36; i++) {
		WCHAR c = p[i], l = c | 32;
		if (i == 8 || i == 13 || i == 18 || i == 23) { if (c != '-') return RPC_S_INVALID_STRING_UUID; continue; }
		int v = c >= '0' && c <= '9' ? c - '0' : l >= 'a' && l <= 'f' ? l - 'a' + 10 : -1;
		if (v < 0) return RPC_S_INVALID_STRING_UUID;
		b[k / 2] = (BYTE)(k & 1 ? b[k / 2] | v : v << 4);
		k++;
	}
	if (p[36]) return RPC_S_INVALID_STRING_UUID;
	u->Data1 = (ULONG)b[0] << 24 | b[1] << 16 | b[2] << 8 | b[3];
	u->Data2 = (WORD)(b[4] << 8 | b[5]);
	u->Data3 = (WORD)(b[6] << 8 | b[7]);
	memcpy(u->Data4, b + 8, 8);
	return RPC_S_OK;
}
EXPORT RPC_STATUS RPC_ENTRY UuidFromStringA(RPC_CSTR s, UUID *u) { WCHAR w[38]; int i = 0; if (!s) return UuidCreateNil(u); for (; i < 37 && s[i]; i++) w[i] = s[i]; w[i] = 0; return UuidFromStringW((RPC_WSTR)w, u); }
EXPORT RPC_STATUS RPC_ENTRY UuidCreateNil(UUID *u) { memset(u, 0, sizeof *u); return RPC_S_OK; }
EXPORT int RPC_ENTRY UuidEqual(UUID *a, UUID *b, RPC_STATUS *s) { static const UUID nil; *s = RPC_S_OK; return !memcmp(a ? a : &nil, b ? b : &nil, sizeof *a); }
EXPORT int RPC_ENTRY UuidIsNil(UUID *a, RPC_STATUS *s) { return UuidEqual(a, NULL, s); }
static int text(const UUID *u, char *t, int n) { return _snprintf(t, n, "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", u->Data1, u->Data2, u->Data3, u->Data4[0], u->Data4[1], u->Data4[2], u->Data4[3], u->Data4[4], u->Data4[5], u->Data4[6], u->Data4[7]); }
EXPORT RPC_STATUS RPC_ENTRY UuidToStringA(UUID *u, RPC_CSTR *out) { if (!(*out = HeapAlloc(GetProcessHeap(), 0, 40))) return RPC_S_OUT_OF_MEMORY; text(u, (char *)*out, 40); return RPC_S_OK; }
EXPORT RPC_STATUS RPC_ENTRY UuidToStringW(UUID *u, RPC_WSTR *out) { char t[40]; if (!(*out = HeapAlloc(GetProcessHeap(), 0, 80))) return RPC_S_OUT_OF_MEMORY; text(u, t, 40); for (int i = 0; (((WCHAR *)*out)[i] = t[i]); i++) ; return RPC_S_OK; }
EXPORT RPC_STATUS RPC_ENTRY RpcStringFreeA(RPC_CSTR *s) { if (*s) HeapFree(GetProcessHeap(), 0, *s); *s = NULL; return RPC_S_OK; }
EXPORT RPC_STATUS RPC_ENTRY RpcStringFreeW(RPC_WSTR *s) { if (*s) HeapFree(GetProcessHeap(), 0, *s); *s = NULL; return RPC_S_OK; }
DLL_MAIN
