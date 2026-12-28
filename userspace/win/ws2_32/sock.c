/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * sock.c: sockets over those of Linux. Every descriptor is in nonblocking mode;
 * a call of a blocking socket waits with poll, so that time limits work and
 * closesocket from another thread ends the wait.
 */
#include "ws2.h"

/* ---- making ------------------------------------------------------------------------------------ */

static int lxfamily(int f) { return f == AF_INET6 ? AF_INET6_LX : f; }

/* our mark in WSAPROTOCOL_INFO.ProviderId: the socket of another process, see WSADuplicateSocket */
#define COPY_MARK 0x52584353u

static int fd_from(DWORD pid, int fd)
{
	int p = (int)lx(LX_pidfd_open, pid, 0);
	if (p < 0) return p;
	int r = (int)lx(LX_pidfd_getfd, p, fd, 0);
	lx(LX_close, p);
	return r;
}

static SOCKET socket_new(int family, int type, int proto, const GUID *from, DWORD flags)
{
	int fd, one = 1;
	if (!started()) return INVALID_SOCKET;
	if (from && from->Data1 == COPY_MARK) {
		DWORD where[2];
		memcpy(where, from->Data4, 8);
		fd = fd_from(where[0], where[1]);
	} else {
		if (family == AF_UNSPEC) family = AF_INET;
		if (family != AF_INET && family != AF_INET6 && family != AF_UNIX) { SetLastError(WSAEAFNOSUPPORT); return INVALID_SOCKET; }
		fd = (int)lx(LX_socket, lxfamily(family), type | SOCK_NONBLOCK_LX | SOCK_CLOEXEC_LX, proto);
		if (fd >= 0) {
			/* Windows: an address in TIME_WAIT can be used again, IPv6 sockets are for IPv6 only */
			if (type == SOCK_STREAM && family != AF_UNIX) lx(LX_setsockopt, fd, 1, 2, &one, 4);
			if (family == AF_INET6) lx(LX_setsockopt, fd, 41, 26, &one, 4);
		}
	}
	if (fd < 0) { SetLastError(wsa_errno(fd)); return INVALID_SOCKET; }
	SOCKET s = sock_adopt(fd, family, type, proto, flags & WSA_FLAG_OVERLAPPED);
	if (s != INVALID_SOCKET && !(flags & WSA_FLAG_NO_HANDLE_INHERIT)) SetHandleInformation((HANDLE)s, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
	return s;
}

EXPORT SOCKET WSAAPI socket(int family, int type, int proto) { return socket_new(family, type, proto, NULL, WSA_FLAG_OVERLAPPED); }
EXPORT SOCKET WSAAPI WSASocketW(int family, int type, int proto, LPWSAPROTOCOL_INFOW i, GROUP g, DWORD flags)
{
	(void)g;
	if (i) { if (family == -1) family = i->iAddressFamily; if (type == -1) type = i->iSocketType; if (proto == -1) proto = i->iProtocol; }
	return socket_new(family, type, proto, i ? &i->ProviderId : NULL, flags);
}
EXPORT SOCKET WSAAPI WSASocketA(int family, int type, int proto, LPWSAPROTOCOL_INFOA i, GROUP g, DWORD flags)
{
	(void)g;
	if (i) { if (family == -1) family = i->iAddressFamily; if (type == -1) type = i->iSocketType; if (proto == -1) proto = i->iProtocol; }
	return socket_new(family, type, proto, i ? &i->ProviderId : NULL, flags);
}

static void describe(int family, int type, int proto, WSAPROTOCOL_INFOW *i)
{
	memset(i, 0, sizeof *i);
	i->dwServiceFlags1 = type == SOCK_STREAM ? XP1_GUARANTEED_DELIVERY | XP1_GUARANTEED_ORDER | XP1_GRACEFUL_CLOSE | XP1_EXPEDITED_DATA | XP1_IFS_HANDLES
		: XP1_CONNECTIONLESS | XP1_MESSAGE_ORIENTED | XP1_SUPPORT_BROADCAST | XP1_SUPPORT_MULTIPOINT | XP1_IFS_HANDLES;
	i->dwProviderFlags = PFL_MATCHES_PROTOCOL_ZERO;
	i->ProviderId = (GUID){ 0x52584e54, 0, 0, { 0, 0, 0, 0, 0, 0, 0, 1 } };
	i->dwCatalogEntryId = 1001 + (family == AF_INET6) * 2 + (type != SOCK_STREAM);
	i->ProtocolChain.ChainLen = 1;
	i->iVersion = 2;
	i->iAddressFamily = family;
	i->iMaxSockAddr = i->iMinSockAddr = family == AF_INET6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in);
	i->iSocketType = type;
	i->iProtocol = proto ? proto : type == SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP;
	i->dwMessageSize = type == SOCK_STREAM ? 0 : 65467;
	lstrcpyW(i->szProtocol, family == AF_INET6 ? (type == SOCK_STREAM ? L"TCP/IPv6" : L"UDP/IPv6") : type == SOCK_STREAM ? L"TCP/IP" : L"UDP/IP");
}
static void narrow(const WSAPROTOCOL_INFOW *w, WSAPROTOCOL_INFOA *a)
{
	memcpy(a, w, offsetof(WSAPROTOCOL_INFOW, szProtocol));
	WideCharToMultiByte(CP_ACP, 0, w->szProtocol, -1, a->szProtocol, sizeof a->szProtocol, NULL, NULL);
}

/*
 * The other process takes the descriptor out of this one (pidfd_getfd). Where
 * the system lets only a parent look into its child, it is told that this one
 * may be looked into.
 */
EXPORT int WSAAPI WSADuplicateSocketW(SOCKET s, DWORD pid, LPWSAPROTOCOL_INFOW i)
{
	struct sock *k;
	int fd = sock_fd(s, &k);
	if (fd < 0) return SOCKET_ERROR;
	if (!i) return no(WSAEFAULT);
	describe(k->family, k->type, k->proto, i);
	DWORD where[2] = { (DWORD)lx(LX_getpid), fd };
	i->ProviderId.Data1 = COPY_MARK;
	memcpy(i->ProviderId.Data4, where, 8);
	lx(LX_prctl, 0x59616d61, pid, 0, 0, 0);
	return 0;
}
EXPORT int WSAAPI WSADuplicateSocketA(SOCKET s, DWORD pid, LPWSAPROTOCOL_INFOA i)
{
	WSAPROTOCOL_INFOW w;
	if (!i) return no(WSAEFAULT);
	if (WSADuplicateSocketW(s, pid, &w)) return SOCKET_ERROR;
	narrow(&w, i);
	return 0;
}

static int enum_protocols(const int *want, void *buf, DWORD *len, BOOL wide)
{
	static const int all[4][3] = { { AF_INET, SOCK_STREAM, IPPROTO_TCP }, { AF_INET, SOCK_DGRAM, IPPROTO_UDP }, { AF_INET6, SOCK_STREAM, IPPROTO_TCP }, { AF_INET6, SOCK_DGRAM, IPPROTO_UDP } };
	DWORD one = wide ? sizeof(WSAPROTOCOL_INFOW) : sizeof(WSAPROTOCOL_INFOA), n = 0, need;
	BOOL take[4];
	for (int i = 0; i < 4; i++) {
		take[i] = !want;
		for (const int *p = want; p && *p; p++) if (*p == all[i][2]) take[i] = TRUE;
		n += take[i];
	}
	need = n * one;
	if (!len) return no(WSAEFAULT);
	if (!buf || *len < need) { *len = need; return no(WSAENOBUFS); }
	BYTE *p = buf;
	for (int i = 0; i < 4; i++) if (take[i]) {
		WSAPROTOCOL_INFOW w;
		describe(all[i][0], all[i][1], all[i][2], &w);
		if (wide) memcpy(p, &w, sizeof w); else narrow(&w, (void *)p);
		p += one;
	}
	return n;
}
EXPORT int WSAAPI WSAEnumProtocolsW(LPINT want, LPWSAPROTOCOL_INFOW buf, LPDWORD len) { return enum_protocols(want, buf, len, TRUE); }
EXPORT int WSAAPI WSAEnumProtocolsA(LPINT want, LPWSAPROTOCOL_INFOA buf, LPDWORD len) { return enum_protocols(want, buf, len, FALSE); }

/* ---- names, connections ------------------------------------------------------------------------- */

EXPORT int WSAAPI bind(SOCKET s, const struct sockaddr *a, int n)
{
	struct sockaddr_storage t;
	int fd = sock_fd(s, NULL);
	if (fd < 0) return SOCKET_ERROR;
	if ((n = addr_in(a, n, &t)) < 0) return no(WSAEFAULT);
	LONG_PTR r = lx(LX_bind, fd, &t, n);
	return r < 0 ? no(wsa_errno(r)) : 0;
}
EXPORT int WSAAPI listen(SOCKET s, int n)
{
	struct sock *k;
	int fd = sock_fd(s, &k);
	if (fd < 0) return SOCKET_ERROR;
	LONG_PTR r = lx(LX_listen, fd, n < 0 ? -n : n == SOMAXCONN ? 4096 : n);
	if (r < 0) return no(wsa_errno(r));
	k->listening = TRUE;
	events_start(k, fd);
	return 0;
}

static int name_of(SOCKET s, int call, struct sockaddr *a, int *n)
{
	struct sockaddr_storage t;
	int len = sizeof t, fd = sock_fd(s, NULL);
	if (fd < 0) return SOCKET_ERROR;
	if (!a || !n) return no(WSAEFAULT);
	LONG_PTR r = lx(call, fd, &t, &len);
	if (r < 0) return no(wsa_errno(r));
	if (*n < len) { *n = len; return no(WSAEFAULT); }
	addr_out(&t);
	memcpy(a, &t, len);
	*n = len;
	return 0;
}
EXPORT int WSAAPI getsockname(SOCKET s, struct sockaddr *a, int *n) { return name_of(s, LX_getsockname, a, n); }
EXPORT int WSAAPI getpeername(SOCKET s, struct sockaddr *a, int *n) { return name_of(s, LX_getpeername, a, n); }

EXPORT SOCKET WSAAPI accept(SOCKET s, struct sockaddr *a, int *n)
{
	struct sock *k;
	struct sockaddr_storage t;
	int fd = sock_fd(s, &k), e;
	if (fd < 0) return INVALID_SOCKET;
	for (;;) {
		int len = sizeof t;
		LONG_PTR r = lx(LX_accept4, fd, &t, &len, SOCK_NONBLOCK_LX | SOCK_CLOEXEC_LX);
		if (r == -E_INTR || r == -103) continue;        /* 103: gone before we came */
		if (r == -E_AGAIN) {
			events_again(k, fd, FD_ACCEPT);
			if (k->nonblock) { SetLastError(WSAEWOULDBLOCK); return INVALID_SOCKET; }
			if ((e = sock_wait(fd, k, IN_LX, 0))) { SetLastError(e); return INVALID_SOCKET; }
			continue;
		}
		if (r < 0) { SetLastError(wsa_errno(r)); return INVALID_SOCKET; }
		events_again(k, fd, FD_ACCEPT);
		if (a && n) {
			addr_out(&t);
			memcpy(a, &t, *n < 0 ? 0 : *n < len ? *n : len);
			*n = len;
		}
		SOCKET c = sock_adopt((int)r, k->family, k->type, k->proto, TRUE);
		struct sock *q;
		int cfd = c == INVALID_SOCKET ? -1 : sock_fd(c, &q);
		if (cfd < 0) return INVALID_SOCKET;
		SetHandleInformation((HANDLE)c, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
		/* a new connection starts with the settings of the one that listened */
		q->nonblock = k->nonblock;
		q->rcvtimeo = k->rcvtimeo;
		q->sndtimeo = k->sndtimeo;
		if (k->event) WSAEventSelect(c, k->event, k->mask); else if (k->wnd) WSAAsyncSelect(c, k->wnd, k->msg, k->mask);
		return c;
	}
}
EXPORT SOCKET WSAAPI WSAAccept(SOCKET s, struct sockaddr *a, LPINT n, LPCONDITIONPROC cond, DWORD_PTR arg)
{
	(void)arg;
	if (cond) { SetLastError(WSAEOPNOTSUPP); return INVALID_SOCKET; }
	return accept(s, a, n);
}

EXPORT int WSAAPI connect(SOCKET s, const struct sockaddr *a, int n)
{
	struct sock *k;
	struct sockaddr_storage t;
	int fd = sock_fd(s, &k), e;
	if (fd < 0) return SOCKET_ERROR;
	if ((n = addr_in(a, n, &t)) < 0) return no(WSAEFAULT);
	/* the watcher may see the end before we have noted the beginning, and must not be asked again after it told */
	BOOL told = k->mask != 0;
	if (told) EnterCriticalSection(&evlock);
	LONG_PTR r = lx(LX_connect, fd, &t, n);
	if (r == -E_INPROGRESS || r == -E_INTR || r == -E_AGAIN) k->connecting = TRUE;
	if (told) {
		if (r >= 0 || k->connecting) events_again(k, fd, FD_CONNECT | FD_WRITE | FD_READ | FD_CLOSE);
		LeaveCriticalSection(&evlock);
	}
	if (r >= 0) return 0;
	if (r != -E_INPROGRESS && r != -E_INTR && r != -E_AGAIN) return no(wsa_errno(r));
	if (k->nonblock) return no(WSAEWOULDBLOCK);
	if ((e = sock_wait(fd, k, OUT_LX, k->sndtimeo))) return no(e);
	k->connecting = FALSE;
	int err = 0, len = 4;
	lx(LX_getsockopt, fd, 1, 4, &err, &len);
	return err ? no(wsa_errno(err)) : 0;
}
EXPORT int WSAAPI WSAConnect(SOCKET s, const struct sockaddr *a, int n, LPWSABUF in, LPWSABUF out, LPQOS q1, LPQOS q2) { (void)in; (void)out; (void)q1; (void)q2; return connect(s, a, n); }

EXPORT int WSAAPI shutdown(SOCKET s, int how)
{
	struct sock *k;
	int fd = sock_fd(s, &k);
	if (fd < 0) return SOCKET_ERROR;
	if (how < 0 || how > 2) return no(WSAEINVAL);
	LONG_PTR r = lx(LX_shutdown, fd, how);
	if (how) k->shut_send = TRUE;
	return r < 0 ? no(wsa_errno(r)) : 0;
}
EXPORT int WSAAPI WSASendDisconnect(SOCKET s, LPWSABUF b) { (void)b; return shutdown(s, SD_SEND); }
EXPORT int WSAAPI WSARecvDisconnect(SOCKET s, LPWSABUF b) { (void)b; return shutdown(s, SD_RECEIVE); }

/* ---- data ------------------------------------------------------------------------------------------ */

static int lxflags(DWORD f)
{
	return (f & MSG_OOB ? MSG_OOB_LX : 0) | (f & MSG_PEEK ? MSG_PEEK_LX : 0) | (f & MSG_DONTROUTE ? MSG_DONTROUTE_LX : 0) | (f & MSG_WAITALL ? MSG_WAITALL_LX : 0);
}

/* one call into the end of a request that may be pending: an overlapped one */
static int later(SOCKET s, RTX_SOCKET_IO *q, LPDWORD got, LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE fn);

#define MANY 16
/* got: bytes; the number of WSABUFs is not limited, long lists go on the heap */
static int receive(SOCKET s, const WSABUF *b, DWORD nb, DWORD *got, DWORD *flags, struct sockaddr *a, int *n)
{
	struct sock *k;
	struct lxiov few[MANY], *v = few;
	struct sockaddr_storage t;
	int fd = sock_fd(s, &k), e = 0;
	DWORD done = 0, all = 0;
	if (fd < 0) return SOCKET_ERROR;
	if (nb && !b) return no(WSAEFAULT);
	if (nb > MANY && !(v = HeapAlloc(GetProcessHeap(), 0, nb * sizeof *v))) return no(WSAENOBUFS);
	for (DWORD i = 0; i < nb; i++) { v[i] = (struct lxiov){ b[i].buf, b[i].len }; all += b[i].len; }
	int f = lxflags(flags ? *flags : 0) & ~MSG_WAITALL_LX;
	BOOL whole = flags && *flags & MSG_WAITALL && k->type == SOCK_STREAM && !(*flags & MSG_PEEK);
	DWORD out = 0, first = 0;
	for (;;) {
		struct lxmsg m = { a ? &t : NULL, a ? sizeof t : 0, 0, v + first, nb - first, NULL, 0, 0, 0 };
		LONG_PTR r = lx(LX_recvmsg, fd, &m, f | MSG_DONTWAIT_LX);
		if (r == -E_INTR) continue;
		if (r == -E_AGAIN) {
			events_again(k, fd, FD_READ);
			if (k->nonblock) { e = WSAEWOULDBLOCK; break; }
			if ((e = sock_wait(fd, k, f & MSG_OOB_LX ? PRI_LX : IN_LX, k->rcvtimeo))) break;
			continue;
		}
		if (r < 0) { e = wsa_errno(r); break; }
		done += r;
		if (m.flags & MSG_TRUNC_LX && k->type != SOCK_STREAM) { e = WSAEMSGSIZE; out = MSG_PARTIAL; }
		if (a && n && m.namelen) { addr_out(&t); memcpy(a, &t, *n < 0 ? 0 : *n < m.namelen ? *n : m.namelen); *n = m.namelen; }
		if (!whole || !r || done >= all) break;
		while (first < nb && (SIZE_T)r >= v[first].len) r -= v[first++].len;
		if (first < nb) { v[first].base = (BYTE *)v[first].base + r; v[first].len -= r; }
	}
	if (v != few) HeapFree(GetProcessHeap(), 0, v);
	if (e && !(done && e != WSAEMSGSIZE)) { if (got) *got = done; if (flags && out) *flags = out; return no(e); }
	events_again(k, fd, FD_READ);
	if (got) *got = done;
	if (flags) *flags = out;
	return 0;
}

static int transmit(SOCKET s, const WSABUF *b, DWORD nb, DWORD *got, DWORD flags, const struct sockaddr *a, int n)
{
	struct sock *k;
	struct lxiov few[MANY], *v = few;
	struct sockaddr_storage t;
	int fd = sock_fd(s, &k), e = 0;
	DWORD done = 0, all = 0, first = 0;
	if (fd < 0) return SOCKET_ERROR;
	if (nb && !b) return no(WSAEFAULT);
	if (a && (n = addr_in(a, n, &t)) < 0) return no(WSAEFAULT);
	if (nb > MANY && !(v = HeapAlloc(GetProcessHeap(), 0, nb * sizeof *v))) return no(WSAENOBUFS);
	for (DWORD i = 0; i < nb; i++) { v[i] = (struct lxiov){ b[i].buf, b[i].len }; all += b[i].len; }
	for (;;) {
		struct lxmsg m = { a ? &t : NULL, a ? n : 0, 0, v + first, nb - first > 1024 ? 1024 : nb - first, NULL, 0, 0, 0 };
		LONG_PTR r = lx(LX_sendmsg, fd, &m, lxflags(flags) | MSG_DONTWAIT_LX | MSG_NOSIGNAL_LX);
		if (r == -E_INTR) continue;
		if (r == -E_AGAIN) {
			events_again(k, fd, FD_WRITE);
			if (k->nonblock) { e = WSAEWOULDBLOCK; break; }
			if ((e = sock_wait(fd, k, OUT_LX, k->sndtimeo))) break;
			continue;
		}
		if (r < 0) { e = r == -E_PIPE ? (k->shut_send ? WSAESHUTDOWN : WSAECONNRESET) : wsa_errno(r); break; }
		done += r;
		if (k->type != SOCK_STREAM || done >= all) break;
		/* a blocking send takes everything; one that must not wait takes what fits */
		while (first < nb && (SIZE_T)r >= v[first].len) r -= v[first++].len;
		if (first < nb) { v[first].base = (BYTE *)v[first].base + r; v[first].len -= r; }
	}
	if (v != few) HeapFree(GetProcessHeap(), 0, v);
	if (got) *got = done;
	if (e && !(done && e == WSAEWOULDBLOCK)) return no(e);
	return 0;
}

EXPORT int WSAAPI recv(SOCKET s, char *p, int n, int flags) { WSABUF b = { n, p }; DWORD got = 0, f = flags; if (n < 0) return no(WSAEFAULT); return receive(s, &b, 1, &got, &f, NULL, NULL) ? SOCKET_ERROR : (int)got; }
EXPORT int WSAAPI recvfrom(SOCKET s, char *p, int n, int flags, struct sockaddr *a, int *an) { WSABUF b = { n, p }; DWORD got = 0, f = flags; if (n < 0) return no(WSAEFAULT); return receive(s, &b, 1, &got, &f, a, an) ? SOCKET_ERROR : (int)got; }
EXPORT int WSAAPI send(SOCKET s, const char *p, int n, int flags) { WSABUF b = { n, (char *)p }; DWORD got = 0; if (n < 0) return no(WSAEFAULT); return transmit(s, &b, 1, &got, flags, NULL, 0) ? SOCKET_ERROR : (int)got; }
EXPORT int WSAAPI sendto(SOCKET s, const char *p, int n, int flags, const struct sockaddr *a, int an) { WSABUF b = { n, (char *)p }; DWORD got = 0; if (n < 0) return no(WSAEFAULT); return transmit(s, &b, 1, &got, flags, a, an) ? SOCKET_ERROR : (int)got; }

/* ---- overlapped ------------------------------------------------------------------------------------- */

static void NTAPI routine(PVOID fn, PIO_STATUS_BLOCK io, ULONG r)
{
	(void)r;
	((LPWSAOVERLAPPED_COMPLETION_ROUTINE)fn)(wsa_status(io->Status), io->Information, (void *)io, 0);
}

static int later(SOCKET s, RTX_SOCKET_IO *q, LPDWORD got, LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE fn)
{
	HANDLE e = fn ? NULL : (HANDLE)((ULONG_PTR)ov->hEvent & ~1ull);
	void *ctx = fn ? (void *)fn : (ULONG_PTR)ov->hEvent & 1 ? NULL : ov;
	q->size = sizeof *q;
	ov->Internal = STATUS_PENDING;
	ov->InternalHigh = 0;
	if (e) NtResetEvent(e, NULL);
	NTSTATUS st = NtDeviceIoControlFile((HANDLE)s, e, fn ? routine : NULL, ctx, (void *)ov, RTX_IOCTL_SOCKET, q, sizeof *q, NULL, 0);
	if (st == STATUS_PENDING) return no(WSA_IO_PENDING);
	if (got) *got = ov->InternalHigh;
	int err = wsa_status(st);
	return err ? no(err) : 0;
}

EXPORT int WSAAPI WSARecvFrom(SOCKET s, LPWSABUF b, DWORD nb, LPDWORD got, LPDWORD flags, struct sockaddr *a, LPINT an, LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE fn)
{
	struct sock *k;
	int fd;
	if (!ov) return receive(s, b, nb, got, flags, a, an);
	if ((fd = sock_fd(s, &k)) < 0) return SOCKET_ERROR;
	if (nb > 64) return no(WSAEINVAL);
	RTX_SOCKET_IO q = { .op = RTX_SOCK_RECV, .bufs = (void *)b, .nbufs = nb, .flags = lxflags(flags ? *flags : 0), .name = a, .namelen = (void *)an, .flags_out = NULL };
	int r = later(s, &q, got, ov, fn);
	if (!r && flags) *flags = 0;
	if (!r) events_again(k, fd, FD_READ);
	return r;
}
EXPORT int WSAAPI WSARecv(SOCKET s, LPWSABUF b, DWORD nb, LPDWORD got, LPDWORD flags, LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE fn) { return WSARecvFrom(s, b, nb, got, flags, NULL, NULL, ov, fn); }
EXPORT int WSAAPI WSASendTo(SOCKET s, LPWSABUF b, DWORD nb, LPDWORD got, DWORD flags, const struct sockaddr *a, int an, LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE fn)
{
	if (!ov) return transmit(s, b, nb, got, flags, a, an);
	if (sock_fd(s, NULL) < 0) return SOCKET_ERROR;
	if (nb > 64) return no(WSAEINVAL);
	RTX_SOCKET_IO q = { .op = RTX_SOCK_SEND, .bufs = (void *)b, .nbufs = nb, .flags = lxflags(flags), .name = (void *)a, .name_size = a ? an : 0 };
	return later(s, &q, got, ov, fn);
}
EXPORT int WSAAPI WSASend(SOCKET s, LPWSABUF b, DWORD nb, LPDWORD got, DWORD flags, LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE fn) { return WSASendTo(s, b, nb, got, flags, NULL, 0, ov, fn); }

EXPORT BOOL WSAAPI WSAGetOverlappedResult(SOCKET s, LPWSAOVERLAPPED ov, LPDWORD got, BOOL wait, LPDWORD flags)
{
	if (sock_fd(s, NULL) < 0) return FALSE;
	if (!ov) return no(WSAEFAULT), FALSE;
	HANDLE e = (HANDLE)((ULONG_PTR)ov->hEvent & ~1ull);
	while (__atomic_load_n((LONG *)&ov->Internal, __ATOMIC_ACQUIRE) == STATUS_PENDING) {
		if (!wait) return no(WSA_IO_INCOMPLETE), FALSE;
		if (WaitForSingleObject(e ? e : (HANDLE)s, INFINITE) == WAIT_FAILED) return FALSE;
	}
	if (got) *got = ov->InternalHigh;
	if (flags) *flags = 0;
	int err = wsa_status((NTSTATUS)ov->Internal);
	if (err) return no(err), FALSE;
	return TRUE;
}

/* ---- functions of mswsock: WSAIoctl hands them out ---------------------------------------------------- */

static BOOL WINAPI accept_ex(SOCKET s, SOCKET c, PVOID buf, DWORD first, DWORD nl, DWORD nr, LPDWORD got, LPOVERLAPPED ov)
{
	struct sock *k, *q;
	int fd = sock_fd(s, &k);
	WSABUF b = { first + nl + nr, buf };
	if (fd < 0 || sock_fd(c, &q) < 0) return FALSE;
	if (!ov) return no(ERROR_INVALID_PARAMETER), FALSE;
	if (!listens(k, sock_fd(s, NULL))) return no(WSAEINVAL), FALSE;
	RTX_SOCKET_IO r = { .op = RTX_SOCK_ACCEPT, .bufs = (void *)&b, .nbufs = 1, .first = first, .local_size = nl, .remote_size = nr, .accept = (void *)c };
	return !later(s, &r, got, ov, NULL);
}
static void WINAPI accept_addrs(PVOID buf, DWORD first, DWORD nl, DWORD nr, struct sockaddr **l, LPINT ln, struct sockaddr **r, LPINT rn)
{
	RTX_SOCKNAME *a = (void *)((BYTE *)buf + first), *b = (void *)((BYTE *)a + nl);
	(void)nr;
	*l = (void *)a->addr;
	*ln = a->len;
	*r = (void *)b->addr;
	*rn = b->len;
}
static BOOL WINAPI connect_ex(SOCKET s, const struct sockaddr *a, int n, PVOID buf, DWORD len, LPDWORD got, LPOVERLAPPED ov)
{
	WSABUF b = { len, buf };
	struct sockaddr_storage me;
	int k = sizeof me;
	if (getsockname(s, (void *)&me, &k)) return FALSE;                     /* WSAEINVAL: not bound */
	if (!((struct sockaddr_in *)&me)->sin_port) return no(WSAEINVAL), FALSE;
	if (!ov) return no(ERROR_INVALID_PARAMETER), FALSE;
	RTX_SOCKET_IO q = { .op = RTX_SOCK_CONNECT, .bufs = (void *)&b, .nbufs = buf && len ? 1 : 0, .name = (void *)a, .name_size = n };
	return !later(s, &q, got, ov, NULL);
}
/* the connection ends; the socket is not used again, so TF_REUSE_SOCKET is refused */
static BOOL WINAPI disconnect_ex(SOCKET s, LPOVERLAPPED ov, DWORD flags, DWORD zero)
{
	(void)zero;
	if (flags & TF_REUSE_SOCKET) return no(WSAEOPNOTSUPP), FALSE;
	if (shutdown(s, SD_SEND)) return FALSE;
	if (ov) { ov->Internal = 0; ov->InternalHigh = 0; if (ov->hEvent) SetEvent(ov->hEvent); }
	return TRUE;
}

/* through a buffer, on the thread that asks: done when it returns */
static BOOL WINAPI transmit_file(SOCKET s, HANDLE f, DWORD all, DWORD each, LPOVERLAPPED ov, LPTRANSMIT_FILE_BUFFERS x, DWORD flags)
{
	struct sock *k;
	int fd = sock_fd(s, &k);
	DWORD got = 0, n, total = 0;
	LARGE_INTEGER at = { 0 };
	BOOL ok = TRUE, was;
	(void)each;
	if (fd < 0) return FALSE;
	if (flags & (TF_DISCONNECT | TF_REUSE_SOCKET) && flags & TF_REUSE_SOCKET) return no(WSAEOPNOTSUPP), FALSE;
	was = k->nonblock;
	k->nonblock = FALSE;
	if (ov) { at.LowPart = ov->Offset; at.HighPart = ov->OffsetHigh; }
	if (x && x->HeadLength) { WSABUF b = { x->HeadLength, x->Head }; got = 0; ok = !transmit(s, &b, 1, &got, 0, NULL, 0); total += got; }
	BYTE *buf = f ? HeapAlloc(GetProcessHeap(), 0, 65536) : NULL;
	if (f && !buf) ok = !no(WSAENOBUFS);
	for (DWORD left = all; ok && f && (!all || left); left -= n) {
		OVERLAPPED o = { 0 };
		o.Offset = at.LowPart;
		o.OffsetHigh = at.HighPart;
		o.hEvent = (HANDLE)1;           /* not to a completion port */
		if (!ReadFile(f, buf, all && left < 65536 ? left : 65536, &n, ov ? &o : NULL)) { if (GetLastError() != ERROR_HANDLE_EOF) ok = FALSE; break; }
		if (!n) break;
		at.QuadPart += n;
		WSABUF b = { n, (char *)buf };
		got = 0;
		ok = !transmit(s, &b, 1, &got, 0, NULL, 0);
		total += got;
	}
	if (buf) HeapFree(GetProcessHeap(), 0, buf);
	if (ok && x && x->TailLength) { WSABUF b = { x->TailLength, x->Tail }; got = 0; ok = !transmit(s, &b, 1, &got, 0, NULL, 0); total += got; }
	k->nonblock = was;
	if (ok && ov) {
		/* told like every other request: an empty one, with the number of bytes, goes through the kernel side */
		WSABUF b = { 0, NULL };
		RTX_SOCKET_IO q = { .op = RTX_SOCK_SEND, .bufs = (void *)&b, .nbufs = 0, .first = total };
		ok = !later(s, &q, NULL, ov, NULL);
	}
	if (ok && flags & TF_DISCONNECT) shutdown(s, SD_SEND);
	return ok;
}

int ioctl_extension(const GUID *g, void **fn)
{
	static const struct { GUID g; void *fn; } all[] = {
		{ WSAID_ACCEPTEX, accept_ex }, { WSAID_GETACCEPTEXSOCKADDRS, accept_addrs }, { WSAID_CONNECTEX, connect_ex },
		{ WSAID_DISCONNECTEX, disconnect_ex }, { WSAID_TRANSMITFILE, transmit_file },
	};
	for (ULONG i = 0; i < COUNT(all); i++) if (!memcmp(g, &all[i].g, sizeof *g)) { *fn = all[i].fn; return 0; }
	return no(WSAEINVAL);
}
