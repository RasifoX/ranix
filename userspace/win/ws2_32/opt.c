/* SPDX-License-Identifier: EUPL-1.2 */
/* opt.c: options, ioctls, select and WSAPoll */
#include "ws2.h"

/* ---- options: level and name of Windows, level and name of Linux ------------------------------- */

struct opt { WORD level, name, lxlevel, lxname; };
static const struct opt opts[] = {
	{ 0xffff, SO_DEBUG, 1, 1 }, { 0xffff, SO_ACCEPTCONN, 1, 30 }, { 0xffff, SO_REUSEADDR, 1, 2 }, { 0xffff, SO_KEEPALIVE, 1, 9 }, { 0xffff, SO_DONTROUTE, 1, 5 },
	{ 0xffff, SO_BROADCAST, 1, 6 }, { 0xffff, SO_OOBINLINE, 1, 10 }, { 0xffff, SO_SNDBUF, 1, 7 }, { 0xffff, SO_RCVBUF, 1, 8 }, { 0xffff, SO_RCVLOWAT, 1, 18 },
	{ IPPROTO_TCP, TCP_NODELAY, 6, 1 }, { IPPROTO_TCP, 3 /* TCP_KEEPIDLE */, 6, 4 }, { IPPROTO_TCP, 17 /* TCP_KEEPINTVL */, 6, 5 }, { IPPROTO_TCP, 16 /* TCP_KEEPCNT */, 6, 6 },
	{ IPPROTO_TCP, 4 /* TCP_MAXSEG */, 6, 2 }, { IPPROTO_TCP, 15 /* TCP_FASTOPEN */, 6, 23 },
	{ IPPROTO_IP, IP_HDRINCL, 0, 3 }, { IPPROTO_IP, IP_TOS, 0, 1 }, { IPPROTO_IP, IP_TTL, 0, 2 }, { IPPROTO_IP, IP_MULTICAST_IF, 0, 32 }, { IPPROTO_IP, IP_MULTICAST_TTL, 0, 33 },
	{ IPPROTO_IP, IP_MULTICAST_LOOP, 0, 34 }, { IPPROTO_IP, IP_ADD_MEMBERSHIP, 0, 35 }, { IPPROTO_IP, IP_DROP_MEMBERSHIP, 0, 36 },
	{ IPPROTO_IPV6, IPV6_V6ONLY, 41, 26 }, { IPPROTO_IPV6, IPV6_UNICAST_HOPS, 41, 16 }, { IPPROTO_IPV6, IPV6_MULTICAST_IF, 41, 17 }, { IPPROTO_IPV6, IPV6_MULTICAST_HOPS, 41, 18 },
	{ IPPROTO_IPV6, IPV6_MULTICAST_LOOP, 41, 19 }, { IPPROTO_IPV6, IPV6_ADD_MEMBERSHIP, 41, 20 }, { IPPROTO_IPV6, IPV6_DROP_MEMBERSHIP, 41, 21 },
};
static const struct opt *option(int level, int name)
{
	for (ULONG i = 0; i < COUNT(opts); i++) if (opts[i].level == level && opts[i].name == name) return &opts[i];
	return NULL;
}

/* a number, given as one byte or four */
static int number(const char *p, int n) { return n >= 4 ? *(const int *)p : n > 0 ? *(const BYTE *)p : 0; }

EXPORT int WSAAPI setsockopt(SOCKET s, int level, int name, const char *p, int n)
{
	struct sock *k;
	int fd = sock_fd(s, &k), v;
	if (fd < 0) return SOCKET_ERROR;
	if (!p && !(level == SOL_SOCKET && name == 0x7010)) return no(WSAEFAULT);
	if (level == SOL_SOCKET) switch (name) {
	case SO_RCVTIMEO: if (n < 4) return no(WSAEFAULT); k->rcvtimeo = number(p, n); return 0;
	case SO_SNDTIMEO: if (n < 4) return no(WSAEFAULT); k->sndtimeo = number(p, n); return 0;
	case SO_LINGER: case SO_DONTLINGER: {
		int l[2] = { 0, 0 };
		if (name == SO_LINGER) { if (n < (int)sizeof(LINGER)) return no(WSAEFAULT); l[0] = ((const LINGER *)p)->l_onoff; l[1] = ((const LINGER *)p)->l_linger; }
		LONG_PTR r = lx(LX_setsockopt, fd, 1, 13, l, 8);
		return r < 0 ? no(wsa_errno(r)) : 0;
	}
	case SO_EXCLUSIVEADDRUSE: return 0;     /* how Linux listens anyway: a second one at the same address is refused */
	case 0x700B:                            /* SO_UPDATE_ACCEPT_CONTEXT, SO_UPDATE_CONNECT_CONTEXT: a socket is complete from the start */
	case 0x7010: k->connecting = FALSE; return 0;
	}
	const struct opt *o = option(level, name);
	if (!o) return no(WSAENOPROTOOPT);
	LONG_PTR r;
	if (o->lxname == 20 || o->lxname == 21 || o->lxname == 35 || o->lxname == 36 || (o->lxlevel == 0 && o->lxname == 32)) r = lx(LX_setsockopt, fd, o->lxlevel, o->lxname, p, n);
	else { v = number(p, n); r = lx(LX_setsockopt, fd, o->lxlevel, o->lxname, &v, 4); }
	return r < 0 ? no(wsa_errno(r)) : 0;
}

EXPORT int WSAAPI getsockopt(SOCKET s, int level, int name, char *p, int *n)
{
	struct sock *k;
	int fd = sock_fd(s, &k), v = 0, len = 4;
	if (fd < 0) return SOCKET_ERROR;
	if (!p || !n || *n < 1) return no(WSAEFAULT);
	if (level == SOL_SOCKET) switch (name) {
	case SO_RCVTIMEO: v = k->rcvtimeo; goto put;
	case SO_SNDTIMEO: v = k->sndtimeo; goto put;
	case SO_TYPE: v = k->type; goto put;
	case SO_ERROR:
		if (lx(LX_getsockopt, fd, 1, 4, &v, &len) < 0) return no(WSAENOTSOCK);
		if (v) v = wsa_errno(v);
		k->connecting = FALSE;
		goto put;
	case SO_EXCLUSIVEADDRUSE: v = 0; goto put;
	case SO_MAX_MSG_SIZE: v = 65507; goto put;
	case SO_LINGER: case SO_DONTLINGER: {
		int l[2] = { 0, 0 };
		len = 8;
		lx(LX_getsockopt, fd, 1, 13, l, &len);
		if (name == SO_DONTLINGER) { v = !l[0]; goto put; }
		if (*n < (int)sizeof(LINGER)) return no(WSAEFAULT);
		*(LINGER *)p = (LINGER){ l[0], l[1] };
		*n = sizeof(LINGER);
		return 0;
	}
	case 0x700C: {                          /* SO_CONNECT_TIME: seconds, or -1 when there is no connection */
		struct sockaddr_storage t;
		len = sizeof t;
		v = lx(LX_getpeername, fd, &t, &len) < 0 ? -1 : 0;
		goto put;
	}
	case SO_PROTOCOL_INFOW: case SO_PROTOCOL_INFOA: {
		int want[2] = { k->type == SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP, 0 }, i = k->family == AF_INET6;
		if (name == SO_PROTOCOL_INFOW) { WSAPROTOCOL_INFOW w[2]; DWORD l = sizeof w; if (*n < (int)sizeof *w) return no(WSAEFAULT); WSAEnumProtocolsW(want, w, &l); memcpy(p, &w[i], *n = sizeof *w); }
		else { WSAPROTOCOL_INFOA w[2]; DWORD l = sizeof w; if (*n < (int)sizeof *w) return no(WSAEFAULT); WSAEnumProtocolsA(want, w, &l); memcpy(p, &w[i], *n = sizeof *w); }
		return 0;
	}
	}
	const struct opt *o = option(level, name);
	if (!o) return no(WSAENOPROTOOPT);
	LONG_PTR r = lx(LX_getsockopt, fd, o->lxlevel, o->lxname, &v, &len);
	if (r < 0) return no(wsa_errno(r));
	if (o->lxlevel == 1 && (o->lxname == 7 || o->lxname == 8)) v /= 2;      /* Linux tells twice what was set */
put:
	if (*n < 4) { *(BYTE *)p = v; *n = 1; } else { *(int *)p = v; *n = 4; }
	return 0;
}

/* ---- ioctls -------------------------------------------------------------------------------------- */

EXPORT int WSAAPI ioctlsocket(SOCKET s, long code, u_long *v)
{
	struct sock *k;
	int fd = sock_fd(s, &k), n = 0;
	if (fd < 0) return SOCKET_ERROR;
	if (!v) return no(WSAEFAULT);
	switch ((ULONG)code) {
	case FIONBIO:
		if (!*v && k->mask) return no(WSAEINVAL);       /* WSAEventSelect holds it nonblocking */
		k->nonblock = *v != 0;
		return 0;
	case FIONREAD: { LONG_PTR r = lx(LX_ioctl, fd, 0x541b, &n); if (r < 0) return no(wsa_errno(r)); *v = n; return 0; }
	case SIOCATMARK: { LONG_PTR r = lx(LX_ioctl, fd, 0x8905, &n); if (r < 0) return no(wsa_errno(r)); *v = n; return 0; }
	}
	return no(WSAEOPNOTSUPP);
}

EXPORT int WSAAPI WSAIoctl(SOCKET s, DWORD code, LPVOID in, DWORD ni, LPVOID out, DWORD nout, LPDWORD got, LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE fn)
{
	int fd = sock_fd(s, NULL), r = 0;
	DWORD n = 0;
	if (fd < 0) return SOCKET_ERROR;
	if (fn) return no(WSAEOPNOTSUPP);
	switch (code) {
	case FIONBIO: if (ni < 4 || !in) return no(WSAEFAULT); r = ioctlsocket(s, FIONBIO, in); break;
	case FIONREAD: case SIOCATMARK: if (nout < 4 || !out) return no(WSAEFAULT); r = ioctlsocket(s, code, out); n = 4; break;
	case SIO_GET_EXTENSION_FUNCTION_POINTER:
		if (ni < sizeof(GUID) || nout < sizeof(void *) || !in || !out) return no(WSAEFAULT);
		r = ioctl_extension(in, out);
		n = sizeof(void *);
		break;
	case 0x98000004: {                      /* SIO_KEEPALIVE_VALS */
		const ULONG *v = in;
		if (ni < 12 || !in) return no(WSAEFAULT);
		int on = v[0] != 0, idle = (v[1] + 999) / 1000, step = (v[2] + 999) / 1000;
		lx(LX_setsockopt, fd, 1, 9, &on, 4);
		if (on) { if (idle < 1) idle = 1; if (step < 1) step = 1; lx(LX_setsockopt, fd, 6, 4, &idle, 4); lx(LX_setsockopt, fd, 6, 5, &step, 4); }
		break;
	}
	case 0x9800000C: break;                 /* SIO_UDP_CONNRESET: a socket without a peer hears nothing of that on Linux */
	default: return no(WSAEOPNOTSUPP);
	}
	if (r) return r;
	if (got) *got = n;
	if (ov) { ov->Internal = 0; ov->InternalHigh = n; if (ov->hEvent) SetEvent(ov->hEvent); }
	return 0;
}

/* ---- waiting for many ------------------------------------------------------------------------------ */

static int poll_all(struct lxpoll *p, ULONG n, LONG64 ms)
{
	ULONGLONG end = ms > 0 ? GetTickCount64() + ms : 0;
	for (;;) {
		LONG64 left = ms > 0 ? (LONG64)(end - GetTickCount64()) : ms;
		if (ms > 0 && left < 0) left = 0;
		LONG_PTR r = lx(LX_poll, p, n, left > 0x7fffffff ? 0x7fffffff : left);
		if (r != -E_INTR) return (int)r;
	}
}

EXPORT int WSAAPI select(int nfds, fd_set *rd, fd_set *wr, fd_set *ex, const PTIMEVAL tv)
{
	fd_set *sets[3] = { rd, wr, ex };
	struct lxpoll few[64], *p = few;
	struct sock **k = NULL, *kfew[64];
	ULONG n = 0, all = 0, i;
	int r, hits = 0;
	(void)nfds;
	if (!started()) return SOCKET_ERROR;
	for (i = 0; i < 3; i++) if (sets[i]) all += sets[i]->fd_count;
	if (!all) return no(WSAEINVAL);
	k = kfew;
	if (all > 64) {
		p = HeapAlloc(GetProcessHeap(), 0, all * (sizeof *p + sizeof *k));
		if (!p) return no(WSAENOBUFS);
		k = (void *)(p + all);
	}
	for (i = 0; i < 3; i++) for (ULONG j = 0; sets[i] && j < sets[i]->fd_count; j++, n++) {
		int fd = sock_fd(sets[i]->fd_array[j], &k[n]);
		if (fd < 0) { if (p != few) HeapFree(GetProcessHeap(), 0, p); return SOCKET_ERROR; }
		p[n] = (struct lxpoll){ fd, i == 0 ? IN_LX : i == 1 ? OUT_LX : PRI_LX, 0 };
	}
	r = poll_all(p, n, tv ? (LONG64)tv->tv_sec * 1000 + (tv->tv_usec + 999) / 1000 : -1);
	if (r < 0) { r = no(wsa_errno(r)); goto out; }
	n = 0;
	for (i = 0; i < 3; i++) if (sets[i]) {
		ULONG c = sets[i]->fd_count, m = 0;
		for (ULONG j = 0; j < c; j++, n++) {
			SHORT v = p[n].revents;
			/* a connection that failed is told in the third set, and only there */
			BOOL failed = v & ERR_LX && k[n]->connecting, hit;
			if (i == 0) hit = v & (IN_LX | HUP_LX | ERR_LX) && !failed;
			else if (i == 1) { hit = v & (OUT_LX | ERR_LX) && !failed; if (hit) k[n]->connecting = FALSE; }
			else hit = v & PRI_LX || failed;
			if (hit) sets[i]->fd_array[m++] = sets[i]->fd_array[j];
		}
		sets[i]->fd_count = m;
		hits += m;
	}
	r = hits;
out:
	if (p != few) HeapFree(GetProcessHeap(), 0, p);
	return r;
}

EXPORT int WSAAPI WSAPoll(LPWSAPOLLFD f, ULONG n, INT ms)
{
	struct lxpoll few[64], *p = few;
	int r, bad = 0;
	if (!started()) return SOCKET_ERROR;
	if (!f || !n) return no(WSAEINVAL);
	if (n > 64 && !(p = HeapAlloc(GetProcessHeap(), 0, n * sizeof *p))) return no(WSAENOBUFS);
	for (ULONG i = 0; i < n; i++) {
		p[i] = (struct lxpoll){ -1, (f[i].events & POLLRDNORM ? IN_LX : 0) | (f[i].events & POLLRDBAND ? PRI_LX : 0) | (f[i].events & POLLWRNORM ? OUT_LX : 0), 0 };
		f[i].revents = 0;
		if ((INT_PTR)f[i].fd < 0) continue;     /* left out on purpose */
		p[i].fd = sock_fd(f[i].fd, NULL);
		if (p[i].fd < 0) { f[i].revents = POLLNVAL; bad++; }
	}
	r = poll_all(p, n, bad ? 0 : ms < 0 ? -1 : ms);
	if (r < 0) r = no(wsa_errno(r));
	else for (ULONG i = 0; i < n; i++) if (p[i].fd >= 0) {
		SHORT v = p[i].revents;
		f[i].revents = (v & IN_LX ? POLLRDNORM : 0) | (v & PRI_LX ? POLLRDBAND : 0) | (v & OUT_LX && !(v & (ERR_LX | HUP_LX)) ? POLLWRNORM : 0) | (v & ERR_LX ? POLLERR : 0) | (v & HUP_LX ? POLLHUP : 0);
	}
	if (p != few) HeapFree(GetProcessHeap(), 0, p);
	return r < 0 ? r : r + bad;
}
