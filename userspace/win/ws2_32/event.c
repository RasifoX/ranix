/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * event.c: WSAEventSelect and WSAAsyncSelect. One thread waits with epoll for all
 * sockets that have an event or a window to tell. A condition is told once, by
 * setting the event or by a message; the call that goes with it (recv for
 * FD_READ, accept for FD_ACCEPT, a send that would have to wait for FD_WRITE)
 * makes it possible again.
 */
#include "ws2.h"

CRITICAL_SECTION evlock;
static int ep = -1;

enum { EP_ADD = 1, EP_DEL = 2, EP_MOD = 3, EP_ONESHOT = 1 << 30 };

/* evlock is held */
static void rearm(struct sock *k, int fd)
{
	struct lxevent e = { EP_ONESHOT, (ULONG64)(ULONG)k->gen << 32 | (k->h & 0xffffffff) };
	if (k->want & (FD_READ | FD_ACCEPT)) e.events |= IN_LX;
	if (k->want & FD_ACCEPT) listens(k, fd);
	if (k->want & FD_CLOSE && !k->listening) e.events |= RDHUP_LX;
	if (k->want & (k->connecting ? FD_CONNECT : FD_WRITE)) e.events |= OUT_LX;
	if (k->want & FD_OOB) e.events |= PRI_LX;
	if (lx(LX_epoll_ctl, ep, k->watched ? EP_MOD : EP_ADD, fd, &e) < 0) lx(LX_epoll_ctl, ep, k->watched ? EP_ADD : EP_MOD, fd, &e);
	k->watched = TRUE;
}

/* user32 is there when somebody has a window. Looked up without evlock: the loader has a lock of its own, and a DllMain may use sockets */
typedef WINBOOL (WINAPI *poster)(HWND, UINT, WPARAM, LPARAM);
static poster post;
static void find_post(void)
{
	HMODULE m = post ? NULL : GetModuleHandleW(L"user32.dll");
	if (m) post = (poster)(void *)GetProcAddress(m, "PostMessageW");
}
static void tell(struct sock *k, LONG what, int bit, int err)
{
	if (!(k->want & what)) return;
	k->want &= ~what;
	k->seen |= what;
	k->errors[bit] = err;
	if (k->wnd) { k->seen &= ~what; if (post) post(k->wnd, k->msg, (WPARAM)k->h, (LPARAM)((ULONG)err << 16 | (ULONG)what)); } else SetEvent(k->event);
}

/* FALSE: neither connected nor listening. Nothing can come, and the kernel would say "hung up" without end; listen and connect wait again */
static BOOL look(struct sock *k, int fd, ULONG ev)
{
	char c;
	if (k->want & FD_ACCEPT ? listens(k, fd) : k->listening) { if (ev & IN_LX) tell(k, FD_ACCEPT, FD_ACCEPT_BIT, 0); return TRUE; }
	if (k->connecting) {
		int err = 0, n = 4;
		if (!(ev & (OUT_LX | ERR_LX | HUP_LX))) return TRUE;
		lx(LX_getsockopt, fd, 1, 4, &err, &n);
		/* what was seen may be from before connect: then it is still under way */
		struct sockaddr_storage a;
		int na = sizeof a;
		if (!err && lx(LX_getpeername, fd, &a, &na) == -107) return TRUE;
		k->connecting = FALSE;
		tell(k, FD_CONNECT, FD_CONNECT_BIT, err ? wsa_errno(err) : 0);
		if (err) return TRUE;
		tell(k, FD_WRITE, FD_WRITE_BIT, 0);
		return TRUE;
	}
	if (ev & PRI_LX) tell(k, FD_OOB, FD_OOB_BIT, 0);
	if (ev & OUT_LX && !(ev & (ERR_LX | HUP_LX))) tell(k, FD_WRITE, FD_WRITE_BIT, 0);
	if (!(ev & (IN_LX | RDHUP_LX | HUP_LX | ERR_LX))) return TRUE;
	struct lxiov v = { &c, 1 };
	struct lxmsg m = { NULL, 0, 0, &v, 1, NULL, 0, 0, 0 };
	LONG_PTR r = lx(LX_recvmsg, fd, &m, MSG_PEEK_LX | MSG_DONTWAIT_LX);
	if (r == -107) return FALSE;
	if (r > 0 || (!r && k->type != SOCK_STREAM)) tell(k, FD_READ, FD_READ_BIT, 0);
	/* the end is told when everything before it has been read */
	else if (!r) tell(k, FD_CLOSE, FD_CLOSE_BIT, 0);
	else if (r != -E_AGAIN && r != -E_INTR) tell(k, FD_CLOSE, FD_CLOSE_BIT, wsa_errno(r));
	return TRUE;
}

static DWORD WINAPI watcher(LPVOID x)
{
	struct lxevent e[32];
	(void)x;
	for (;;) {
		LONG_PTR n = lx(LX_epoll_wait, ep, e, 32, -1);
		EnterCriticalSection(&evlock);
		for (LONG_PTR i = 0; i < n; i++) {
			struct sock *k;
			int fd = sock_fd((SOCKET)(e[i].data & 0xffffffff), &k);
			if (fd < 0 || (ULONG)k->gen != e[i].data >> 32 || !k->mask) continue;
			LONG before = k->want;
			if (!look(k, fd, e[i].events)) continue;
			/* only the end is still wanted while data lies there: the next recv asks again */
			if (k->want && !(k->want == before && k->want == FD_CLOSE)) rearm(k, fd);
		}
		LeaveCriticalSection(&evlock);
	}
	return 0;
}

static int watch(SOCKET s, WSAEVENT ev, HWND w, UINT msg, long mask)
{
	struct sock *k;
	int fd = sock_fd(s, &k);
	if (fd < 0) return SOCKET_ERROR;
	if (mask && !ev && !w) return no(WSAEINVAL);
	if (w) find_post();
	EnterCriticalSection(&evlock);
	if (ep < 0 && mask) {
		HANDLE t;
		ep = (int)lx(LX_epoll_create1, SOCK_CLOEXEC_LX);
		started();
		t = CreateThread(NULL, 0, watcher, NULL, 0, NULL);
		if (t) CloseHandle(t);
	}
	k->event = mask ? ev : NULL;
	k->wnd = mask ? w : NULL;
	k->msg = msg;
	k->mask = k->want = mask;
	k->seen = 0;
	k->nonblock = TRUE;
	if (mask) rearm(k, fd);
	else if (k->watched) { lx(LX_epoll_ctl, ep, EP_DEL, fd, NULL); k->watched = FALSE; }
	LeaveCriticalSection(&evlock);
	return 0;
}

EXPORT int WSAAPI WSAEventSelect(SOCKET s, WSAEVENT ev, long mask) { return watch(s, ev, NULL, 0, mask); }
EXPORT int WSAAPI WSAAsyncSelect(SOCKET s, HWND w, u_int msg, long mask) { return watch(s, NULL, w, msg, mask); }

void events_again(struct sock *k, int fd, LONG what)
{
	if (!k->mask) return;
	EnterCriticalSection(&evlock);
	LONG more = what & k->mask & ~k->want;
	/* data came again: the end can be seen from here on */
	if (more || what & FD_READ) { k->want |= more; rearm(k, fd); }
	LeaveCriticalSection(&evlock);
}

/* it listens or connects from now on */
void events_start(struct sock *k, int fd)
{
	if (!k->mask) return;
	EnterCriticalSection(&evlock);
	k->want |= k->mask;
	rearm(k, fd);
	LeaveCriticalSection(&evlock);
}

void events_forget(struct sock *k)
{
	if (!k->mask && !k->watched) return;
	EnterCriticalSection(&evlock);
	int fd;
	if (k->watched && NT_SUCCESS(NtRtxHandleToFd((HANDLE)k->h, RTX_FD_BORROW, &fd))) lx(LX_epoll_ctl, ep, EP_DEL, fd, NULL);
	k->mask = k->want = k->seen = 0;
	k->event = NULL;
	k->wnd = NULL;
	k->watched = FALSE;
	LeaveCriticalSection(&evlock);
}

EXPORT int WSAAPI WSAEnumNetworkEvents(SOCKET s, WSAEVENT ev, LPWSANETWORKEVENTS out)
{
	struct sock *k;
	if (sock_fd(s, &k) < 0) return SOCKET_ERROR;
	if (!out) return no(WSAEFAULT);
	EnterCriticalSection(&evlock);
	out->lNetworkEvents = k->seen;
	for (int i = 0; i < FD_MAX_EVENTS; i++) if (k->seen >> i & 1) out->iErrorCode[i] = k->errors[i];
	k->seen = 0;
	if (ev) ResetEvent(ev);
	LeaveCriticalSection(&evlock);
	return 0;
}

/* window messages about sockets: not here; the program hears it at once */

EXPORT WSAEVENT WSAAPI WSACreateEvent(void) { return CreateEventW(NULL, TRUE, FALSE, NULL); }
EXPORT BOOL WSAAPI WSACloseEvent(WSAEVENT e) { return CloseHandle(e); }
EXPORT BOOL WSAAPI WSASetEvent(WSAEVENT e) { return SetEvent(e); }
EXPORT BOOL WSAAPI WSAResetEvent(WSAEVENT e) { return ResetEvent(e); }
EXPORT DWORD WSAAPI WSAWaitForMultipleEvents(DWORD n, const WSAEVENT *e, BOOL all, DWORD ms, BOOL alert) { return WaitForMultipleObjectsEx(n, e, all, ms, alert); }
