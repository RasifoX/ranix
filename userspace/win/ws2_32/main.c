/* SPDX-License-Identifier: EUPL-1.2 */
/* main.c: start and end, errors, byte order, what we know of each socket */
#include "ws2.h"

static LONG starts;

EXPORT int WSAAPI WSAStartup(WORD want, LPWSADATA d)
{
	if (!d) return WSAEFAULT;
	if (!LOBYTE(want)) return WSAVERNOTSUPPORTED;
	memset(d, 0, sizeof *d);
	d->wVersion = LOBYTE(want) > 2 || (LOBYTE(want) == 2 && HIBYTE(want) > 2) ? MAKEWORD(2, 2) : want;
	d->wHighVersion = MAKEWORD(2, 2);
	if (LOBYTE(want) < 2) { d->iMaxSockets = 32767; d->iMaxUdpDg = 65467; }
	lstrcpyA(d->szDescription, "WinSock 2.0");
	lstrcpyA(d->szSystemStatus, "Running");
	InterlockedIncrement(&starts);
	return 0;
}
EXPORT int WSAAPI WSACleanup(void)
{
	if (starts <= 0) return no(WSANOTINITIALISED);
	InterlockedDecrement(&starts);
	return 0;
}
BOOL started(void) { if (starts > 0) return TRUE; SetLastError(WSANOTINITIALISED); return FALSE; }
EXPORT int WSAAPI WSAGetLastError(void) { return GetLastError(); }
EXPORT void WSAAPI WSASetLastError(int e) { SetLastError(e); }
EXPORT int WSAAPI __WSAFDIsSet(SOCKET s, fd_set *f) { for (u_int i = 0; i < f->fd_count; i++) if (f->fd_array[i] == s) return 1; return 0; }

EXPORT int WSAAPI WSAHtonl(SOCKET s, u_long v, u_long *o) { (void)s; if (!o) { WSASetLastError(WSAEFAULT); return SOCKET_ERROR; } *o = __builtin_bswap32(v); return 0; }
EXPORT int WSAAPI WSANtohl(SOCKET s, u_long v, u_long *o) { return WSAHtonl(s, v, o); }
EXPORT int WSAAPI WSAHtons(SOCKET s, u_short v, u_short *o) { (void)s; if (!o) { WSASetLastError(WSAEFAULT); return SOCKET_ERROR; } *o = __builtin_bswap16(v); return 0; }
EXPORT int WSAAPI WSANtohs(SOCKET s, u_short v, u_short *o) { return WSAHtons(s, v, o); }
EXPORT u_long WSAAPI htonl(u_long v) { return __builtin_bswap32(v); }
EXPORT u_long WSAAPI ntohl(u_long v) { return __builtin_bswap32(v); }
EXPORT u_short WSAAPI htons(u_short v) { return __builtin_bswap16(v); }
EXPORT u_short WSAAPI ntohs(u_short v) { return __builtin_bswap16(v); }

/* the numbers of Linux, those of asm-generic */
static const WORD errs[][2] = {
	{ 1, WSAEACCES }, { 4, WSAEINTR }, { 9, WSAENOTSOCK }, { 11, WSAEWOULDBLOCK }, { 12, WSAENOBUFS }, { 13, WSAEACCES }, { 14, WSAEFAULT }, { 22, WSAEINVAL },
	{ 23, WSAEMFILE }, { 24, WSAEMFILE }, { 32, WSAECONNRESET }, { 88, WSAENOTSOCK }, { 89, WSAEDESTADDRREQ }, { 90, WSAEMSGSIZE }, { 91, WSAEPROTOTYPE },
	{ 92, WSAENOPROTOOPT }, { 93, WSAEPROTONOSUPPORT }, { 94, WSAESOCKTNOSUPPORT }, { 95, WSAEOPNOTSUPP }, { 96, WSAEPFNOSUPPORT }, { 97, WSAEAFNOSUPPORT },
	{ 98, WSAEADDRINUSE }, { 99, WSAEADDRNOTAVAIL }, { 100, WSAENETDOWN }, { 101, WSAENETUNREACH }, { 102, WSAENETRESET }, { 103, WSAECONNABORTED },
	{ 104, WSAECONNRESET }, { 105, WSAENOBUFS }, { 106, WSAEISCONN }, { 107, WSAENOTCONN }, { 108, WSAESHUTDOWN }, { 110, WSAETIMEDOUT }, { 111, WSAECONNREFUSED },
	{ 112, WSAEHOSTDOWN }, { 113, WSAEHOSTUNREACH }, { 114, WSAEALREADY }, { 115, WSAEWOULDBLOCK },
};
int wsa_errno(int e)
{
	if (e < 0) e = -e;
	for (ULONG i = 0; i < COUNT(errs); i++) if (errs[i][0] == e) return errs[i][1];
	return WSAEINVAL;
}

/* the end of an overlapped request, see sock_status of the kernel side */
int wsa_status(NTSTATUS st)
{
	switch ((ULONG)st) {
	case 0: return 0;
	case 0x103: return WSA_IO_INCOMPLETE;
	case 0xC0000120: return WSA_OPERATION_ABORTED;
	case 0x80000005: return WSAEMSGSIZE;
	case 0xC000020D: return WSAECONNRESET;
	case 0xC0000241: return WSAECONNABORTED;
	case 0xC0000236: return WSAECONNREFUSED;
	case 0xC00000B5: return WSAETIMEDOUT;
	case 0xC000023C: return WSAENETUNREACH;
	case 0xC000023D: return WSAEHOSTUNREACH;
	case 0xC0000140: return WSAENOTCONN;
	case 0xC000020A: return WSAEADDRINUSE;
	case 0xC0000207: return WSAEADDRNOTAVAIL;
	case 0xC000023B: return WSAEISCONN;
	case 0xC0000008: case 0xC0000024: case 0xC0000010: return WSAENOTSOCK;
	case 0xC0000022: return WSAEACCES;
	case 0xC0000017: case 0xC000009A: return WSAENOBUFS;
	case 0xC0000005: return WSAEFAULT;
	default: return NT_SUCCESS(st) ? 0 : WSAEINVAL;
	}
}

/* ---- sockets ---------------------------------------------------------------------------------- */

#define PAGESOCKS 256
static struct sock *pages[4096];

static struct sock *place(SOCKET s)
{
	ULONG64 i = s / 4;
	if (s == INVALID_SOCKET || i / PAGESOCKS >= COUNT(pages)) return NULL;
	struct sock *volatile *p = &pages[i / PAGESOCKS];
	if (!*p) {
		void *n = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, PAGESOCKS * sizeof(struct sock));
		if (!n) return NULL;
		if (InterlockedCompareExchangePointer((void *volatile *)p, n, NULL)) HeapFree(GetProcessHeap(), 0, n);
	}
	return *p + i % PAGESOCKS;
}

static int opt_int(int fd, int name) { int v = 0, n = 4; return lx(LX_getsockopt, fd, 1, name, &v, &n) < 0 ? -1 : v; }

/* a copy of the socket, here or in another process, may have called listen: only yes is kept */
BOOL listens(struct sock *k, int fd)
{
	if (!k->listening && opt_int(fd, 30) > 0) k->listening = TRUE;
	return k->listening;
}

int sock_fd(SOCKET s, struct sock **p)
{
	int fd;
	struct sock *k = NULL;
	if (!started()) return -1;
	if (s == INVALID_SOCKET || !NT_SUCCESS(NtRtxHandleToFd((HANDLE)s, RTX_FD_BORROW, &fd)) || !(k = place(s))) return no(WSAENOTSOCK);
	if (!k->known) {                /* from a parent, or a copy made with DuplicateHandle */
		int type = opt_int(fd, 3);
		if (type < 0) return no(WSAENOTSOCK);
		k->h = s;
		k->type = type;
		k->proto = opt_int(fd, 38);
		k->family = opt_int(fd, 39) == AF_INET6_LX ? AF_INET6 : AF_INET;
		k->listening = opt_int(fd, 30) > 0;
		lx(LX_fcntl, fd, 4, lx(LX_fcntl, fd, 3, 0) | SOCK_NONBLOCK_LX);
		k->known = 1;
	}
	if (p) *p = k;
	return fd;
}

SOCKET sock_adopt(int fd, int family, int type, int proto, BOOL overlapped)
{
	HANDLE h;
	NTSTATUS st = NtRtxFdToHandle(fd, GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE | 0x1f01ff, overlapped ? RTX_FD_OVERLAPPED : 0, &h);
	lx(LX_close, fd);
	struct sock *k = NT_SUCCESS(st) ? place((SOCKET)h) : NULL;
	if (!k) { if (NT_SUCCESS(st)) NtClose(h); SetLastError(WSAENOBUFS); return INVALID_SOCKET; }
	LONG gen = k->gen, users = k->users;
	memset(k, 0, sizeof *k);
	k->h = (SOCKET)h;
	k->gen = gen + 1;
	k->users = users;
	k->family = family;
	k->type = type;
	k->proto = proto;
	k->known = 1;
	return (SOCKET)h;
}

EXPORT int WSAAPI closesocket(SOCKET s)
{
	struct sock *k;
	IO_STATUS_BLOCK io;
	int fd = sock_fd(s, &k);
	if (fd < 0) return SOCKET_ERROR;
	events_forget(k);
	k->known = 0;
	InterlockedIncrement(&k->gen);
	NtCancelIoFileEx((HANDLE)s, NULL, &io);
	if (k->users > 0) lx(LX_shutdown, fd, 2);       /* whoever waits inside wakes up */
	NtClose((HANDLE)s);
	return 0;
}

int sock_wait(int fd, struct sock *k, int events, DWORD ms)
{
	LONG gen = k->gen;
	ULONGLONG end = ms ? GetTickCount64() + ms : 0;
	int now;
	InterlockedIncrement(&k->users);
	/* closed since the caller looked: the descriptor may be another file by now */
	if (!NT_SUCCESS(NtRtxHandleToFd((HANDLE)k->h, RTX_FD_BORROW, &now)) || now != fd) { InterlockedDecrement(&k->users); return WSAEINTR; }
	for (;;) {
		struct lxpoll p = { fd, events, 0 };
		LONG64 left = ms ? (LONG64)(end - GetTickCount64()) : -1;
		if (ms && left < 0) left = 0;
		LONG_PTR r = lx(LX_poll, &p, 1, left > 0x7fffffff ? 0x7fffffff : left);
		int e = r > 0 ? 0 : !r ? WSAETIMEDOUT : r == -E_INTR ? -1 : wsa_errno(r);
		if (k->gen != gen) e = WSAEINTR;        /* closed meanwhile */
		if (e == -1) continue;
		InterlockedDecrement(&k->users);
		return e;
	}
}

void addr_out(void *a) { USHORT *f = a; if (*f == AF_INET6_LX) *f = AF_INET6; }
int addr_in(const struct sockaddr *a, int n, struct sockaddr_storage *out)
{
	if (!a || n < 2) return -1;
	if (n > (int)sizeof *out) n = sizeof *out;
	memcpy(out, a, n);
	if (out->ss_family == AF_INET6) { out->ss_family = AF_INET6_LX; if (n > (int)sizeof(struct sockaddr_in6)) n = sizeof(struct sockaddr_in6); }
	return n;
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID r)
{
	(void)r;
	if (why == DLL_PROCESS_ATTACH) { DisableThreadLibraryCalls(h); InitializeCriticalSection(&evlock); }
	return TRUE;
}
