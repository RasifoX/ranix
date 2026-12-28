/* SPDX-License-Identifier: EUPL-1.2 */
/* sensapi.dll: is there a network */
#include "small.h"
#include <winsock2.h>
#include <iphlpapi.h>

typedef ULONG (WINAPI *adapters)(ULONG, ULONG, void *, IP_ADAPTER_ADDRESSES *, ULONG *);
EXPORT WINBOOL WINAPI IsNetworkAlive(DWORD *kind)
{
	HMODULE m = LoadLibraryW(L"iphlpapi.dll");
	adapters get = m ? (adapters)(void *)GetProcAddress(m, "GetAdaptersAddresses") : NULL;
	ULONG n = 32768;
	IP_ADAPTER_ADDRESSES *a = get ? HeapAlloc(GetProcessHeap(), 0, n) : NULL;
	BOOL up = FALSE;
	if (a && !get(0, 0, NULL, a, &n)) for (IP_ADAPTER_ADDRESSES *i = a; i; i = i->Next) if (i->OperStatus == IfOperStatusUp && i->IfType != IF_TYPE_SOFTWARE_LOOPBACK && i->FirstUnicastAddress) up = TRUE;
	if (a) HeapFree(GetProcessHeap(), 0, a);
	if (kind) *kind = up ? 1 : 0;                                       /* NETWORK_ALIVE_LAN */
	SetLastError(up ? 0 : ERROR_NO_NETWORK);
	return up;
}
EXPORT WINBOOL WINAPI IsDestinationReachableA(const char *to, void *info) { (void)info; if (!to || !*to) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; } return IsNetworkAlive(NULL); }
EXPORT WINBOOL WINAPI IsDestinationReachableW(const WCHAR *to, void *info) { (void)info; if (!to || !*to) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; } return IsNetworkAlive(NULL); }
DLL_MAIN
