/* SPDX-License-Identifier: EUPL-1.2 */
/* wsock32.dll: version 1.1 of the sockets, by ws2_32.dll. What differs between the two are
 * the numbers it is linked by (wsock32.def) and those of the options of IP, which follow
 * Steve Deering's code for multicast here and 4.4BSD there. */
#include <winsock2.h>
#include <ws2tcpip.h>
#include "small.h"

static int option(int level, int o)
{
	static const int now[] = { 0, IP_OPTIONS, IP_MULTICAST_IF, IP_MULTICAST_TTL, IP_MULTICAST_LOOP, IP_ADD_MEMBERSHIP, IP_DROP_MEMBERSHIP, IP_TTL, IP_TOS, IP_DONTFRAGMENT };
	return level == IPPROTO_IP && o > 0 && o < (int)COUNT(now) ? now[o] : o;
}
int WINAPI rx11_getsockopt(SOCKET s, int level, int o, char *v, int *n) { return getsockopt(s, level, option(level, o), v, n); }
int WINAPI rx11_setsockopt(SOCKET s, int level, int o, const char *v, int n) { return setsockopt(s, level, option(level, o), v, n); }
EXPORT int WINAPI WSARecvEx(SOCKET s, char *b, int n, int *flags)
{
	WSABUF w = { (ULONG)n, b };
	DWORD got = 0, f = flags ? (DWORD)*flags : 0;
	if (WSARecv(s, &w, 1, &got, &f, NULL, NULL)) return SOCKET_ERROR;
	if (flags) *flags = (int)f;
	return (int)got;
}
DLL_MAIN
