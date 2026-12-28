/* SPDX-License-Identifier: EUPL-1.2 */
/* t_sock.c: Winsock: streams and datagrams on 127.0.0.1, select, WSAPoll, events, overlapped calls with events and completion ports, AcceptEx, TransmitFile, names */
#define _WIN32_WINNT 0x0A00
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <windows.h>
#include "check.h"

static struct sockaddr_in at(int port) { struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) }; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); return a; }
static SOCKET listener(struct sockaddr_in *a)
{
	SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
	int n = sizeof *a;
	*a = at(0);
	IS(s != INVALID_SOCKET && !bind(s, (void *)a, n) && !listen(s, 5) && !getsockname(s, (void *)a, &n) && a->sin_port);
	return s;
}
static void pair(SOCKET *x, SOCKET *y)
{
	struct sockaddr_in a, b;
	int n = sizeof b;
	SOCKET l = listener(&a);
	*x = socket(AF_INET, SOCK_STREAM, 0);
	IS(!connect(*x, (void *)&a, sizeof a));
	*y = accept(l, (void *)&b, &n);
	IS(*y != INVALID_SOCKET && b.sin_addr.s_addr == htonl(INADDR_LOOPBACK));
	closesocket(l);
}

static void before(void) { NOT(socket(AF_INET, SOCK_STREAM, 0) != INVALID_SOCKET, WSANOTINITIALISED); }

static void streams(void)
{
	SOCKET x, y;
	char b[64];
	u_long on = 1, n = 99;
	DWORD ms = 80, t0;
	int v = 0, k = sizeof v;
	pair(&x, &y);
	IS(send(x, "hello", 5, 0) == 5 && recv(y, b, 2, MSG_PEEK) == 2 && recv(y, b, sizeof b, 0) == 5 && !memcmp(b, "hello", 5));
	WSABUF w[2] = { { 3, "abc" }, { 2, "de" } }, r[2] = { { 1, b }, { 9, b + 10 } };
	DWORD got = 0, f = 0;
	IS(!WSASend(x, w, 2, &got, 0, NULL, NULL) && got == 5);
	IS(!WSARecv(y, r, 2, &got, &f, NULL, NULL) && got == 5 && b[0] == 'a' && !memcmp(b + 10, "bcde", 4));
	setsockopt(y, SOL_SOCKET, SO_RCVTIMEO, (char *)&ms, 4);
	t0 = GetTickCount();
	NOT(recv(y, b, 1, 0) != SOCKET_ERROR, WSAETIMEDOUT);
	IS(GetTickCount() - t0 >= 60);
	IS(!ioctlsocket(y, FIONBIO, &on));
	NOT(recv(y, b, 1, 0) != SOCKET_ERROR, WSAEWOULDBLOCK);
	IS(!ioctlsocket(y, FIONREAD, &n) && n == 0);
	IS(!getsockopt(y, SOL_SOCKET, SO_TYPE, (char *)&v, &k) && v == SOCK_STREAM);
	IS(!getsockopt(y, SOL_SOCKET, SO_ERROR, (char *)&v, &k) && v == 0);
	IS(!shutdown(x, SD_SEND));
	Sleep(20);
	IS(recv(y, b, 1, 0) == 0);
	NOT(send(x, "a", 1, 0) != SOCKET_ERROR, WSAESHUTDOWN);
	closesocket(x);
	closesocket(y);
	NOT(send(x, "a", 1, 0) != SOCKET_ERROR, WSAENOTSOCK);
	struct sockaddr_in a;
	closesocket(listener(&a));
	x = socket(AF_INET, SOCK_STREAM, 0);
	NOT(!connect(x, (void *)&a, sizeof a), WSAECONNREFUSED);
	closesocket(x);
	/* the address is taken */
	SOCKET l = listener(&a);
	y = socket(AF_INET, SOCK_STREAM, 0);
	NOT(!bind(y, (void *)&a, sizeof a), WSAEADDRINUSE);
	closesocket(y);
	closesocket(l);
}

static void datagrams(void)
{
	struct sockaddr_in a = at(0), b;
	int n = sizeof a;
	char c[8];
	SOCKET x = socket(AF_INET, SOCK_DGRAM, 0), y = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	IS(!bind(y, (void *)&a, sizeof a) && !getsockname(y, (void *)&a, &n));
	IS(sendto(x, "0123456789", 10, 0, (void *)&a, sizeof a) == 10 && sendto(x, "", 0, 0, (void *)&a, sizeof a) == 0);
	n = sizeof b;
	NOT(recvfrom(y, c, 4, 0, (void *)&b, &n) != SOCKET_ERROR, WSAEMSGSIZE);
	IS(!memcmp(c, "0123", 4) && b.sin_family == AF_INET);
	IS(recvfrom(y, c, 4, 0, NULL, NULL) == 0);
	closesocket(x);
	closesocket(y);
}

static DWORD WINAPI later(void *p) { Sleep(50); send((SOCKET)p, "x", 1, 0); return 0; }
static void waits(void)
{
	SOCKET x, y;
	struct timeval tv = { 0, 30000 }, none = { 0, 0 };
	fd_set r, w;
	char c;
	pair(&x, &y);
	FD_ZERO(&r); FD_SET(x, &r); FD_SET(y, &r); w = r;
	IS(select(0, &r, &w, NULL, &none) == 2 && !r.fd_count && w.fd_count == 2);
	FD_ZERO(&r); FD_SET(y, &r);
	IS(select(0, &r, NULL, NULL, &tv) == 0);
	NOT(select(0, NULL, NULL, NULL, &tv) != SOCKET_ERROR, WSAEINVAL);
	CloseHandle(CreateThread(NULL, 0, later, (void *)x, 0, NULL));
	FD_ZERO(&r); FD_SET(y, &r);
	IS(select(0, &r, NULL, NULL, NULL) == 1 && FD_ISSET(y, &r));
	WSAPOLLFD p[2] = { { x, POLLIN, 0 }, { y, POLLIN | POLLOUT, 0 } };
	IS(WSAPoll(p, 2, 1000) == 1 && !p[0].revents && p[1].revents == (POLLRDNORM | POLLWRNORM));
	/* events: told once until the matching call */
	WSAEVENT e = WSACreateEvent();
	WSANETWORKEVENTS ne;
	recv(y, &c, 1, 0);
	IS(!WSAEventSelect(y, e, FD_READ | FD_CLOSE));
	IS(WSAWaitForMultipleEvents(1, &e, FALSE, 30, FALSE) == WSA_WAIT_TIMEOUT);
	send(x, "y", 1, 0);
	IS(WSAWaitForMultipleEvents(1, &e, FALSE, 2000, FALSE) == WSA_WAIT_EVENT_0);
	IS(!WSAEnumNetworkEvents(y, e, &ne) && ne.lNetworkEvents == FD_READ && !ne.iErrorCode[FD_READ_BIT]);
	IS(WaitForSingleObject(e, 30) == WAIT_TIMEOUT);
	IS(recv(y, &c, 1, 0) == 1 && c == 'y');
	closesocket(x);
	IS(WaitForSingleObject(e, 2000) == WAIT_OBJECT_0 && !WSAEnumNetworkEvents(y, e, &ne) && ne.lNetworkEvents == FD_CLOSE);
	IS(!WSAEventSelect(y, NULL, 0));
	WSACloseEvent(e);
	closesocket(y);
}

static void *ext(SOCKET s, GUID g) { void *f = NULL; DWORD n; IS(!WSAIoctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER, &g, sizeof g, &f, sizeof f, &n, NULL, NULL) && f); return f; }
static int told;
static void CALLBACK routine(DWORD e, DWORD n, LPWSAOVERLAPPED o, DWORD f) { (void)o; (void)f; told = e ? -1 : (int)n; }
static void overlapped(void)
{
	SOCKET x, y;
	char b[64] = "";
	DWORD got, f = 0;
	ULONG_PTR key;
	OVERLAPPED o = { .hEvent = CreateEventW(NULL, TRUE, FALSE, NULL) }, *po;
	WSABUF w = { sizeof b, b };
	pair(&x, &y);
	NOT(!WSARecv(y, &w, 1, NULL, &f, &o, NULL), WSA_IO_PENDING);
	NOT(WSAGetOverlappedResult(y, &o, &got, FALSE, &f), WSA_IO_INCOMPLETE);
	send(x, "later", 5, 0);
	IS(WSAGetOverlappedResult(y, &o, &got, TRUE, &f) && got == 5 && !memcmp(b, "later", 5));
	/* cancelled */
	NOT(!WSARecv(y, &w, 1, NULL, &f, &o, NULL), WSA_IO_PENDING);
	IS(CancelIoEx((HANDLE)y, &o));
	NOT(WSAGetOverlappedResult(y, &o, &got, TRUE, &f), WSA_OPERATION_ABORTED);
	/* a routine runs in an alertable wait */
	WSAOVERLAPPED ro = { 0 };
	NOT(!WSARecv(y, &w, 1, NULL, &f, &ro, routine), WSA_IO_PENDING);
	send(x, "abc", 3, 0);
	IS(SleepEx(2000, TRUE) == WAIT_IO_COMPLETION && told == 3);
	/* a port, also for ReadFile and WriteFile */
	HANDLE port = CreateIoCompletionPort((HANDLE)y, NULL, 77, 0);
	OVERLAPPED q = { 0 };
	IS(port != NULL);
	NOT(ReadFile((HANDLE)y, b, sizeof b, NULL, &q), ERROR_IO_PENDING);
	send(x, "port", 4, 0);
	IS(GetQueuedCompletionStatus(port, &got, &key, &po, 2000) && got == 4 && key == 77 && po == &q);
	OVERLAPPED q2 = { 0 };
	IS(WriteFile((HANDLE)y, "back", 4, NULL, &q2) || GetLastError() == ERROR_IO_PENDING);
	IS(GetQueuedCompletionStatus(port, &got, &key, &po, 2000) && got == 4 && po == &q2 && recv(x, b, sizeof b, 0) == 4);
	/* the other side goes: 0 bytes */
	NOT(ReadFile((HANDLE)y, b, sizeof b, NULL, &q), ERROR_IO_PENDING);
	closesocket(x);
	IS(GetQueuedCompletionStatus(port, &got, &key, &po, 2000) && got == 0 && po == &q);
	closesocket(y);

	/* AcceptEx with the first bytes, DisconnectEx, TransmitFile */
	struct sockaddr_in a, *la, *ra;
	int nl, nr;
	SOCKET l = listener(&a);
	LPFN_ACCEPTEX acceptex = ext(l, (GUID)WSAID_ACCEPTEX);
	LPFN_GETACCEPTEXSOCKADDRS names = ext(l, (GUID)WSAID_GETACCEPTEXSOCKADDRS);
	LPFN_TRANSMITFILE transmit = ext(l, (GUID)WSAID_TRANSMITFILE);
	LPFN_CONNECTEX connectex = ext(l, (GUID)WSAID_CONNECTEX);
	char ab[128 + 2 * (sizeof a + 16)];
	y = socket(AF_INET, SOCK_STREAM, 0);
	IS(CreateIoCompletionPort((HANDLE)l, port, 88, 0) == port);
	memset(&q, 0, sizeof q);
	NOT(acceptex(l, y, ab, 128, sizeof a + 16, sizeof a + 16, &got, &q), ERROR_IO_PENDING);
	x = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in any = { .sin_family = AF_INET };
	OVERLAPPED c = { .hEvent = o.hEvent };
	NOT(connectex(x, (void *)&a, sizeof a, NULL, 0, NULL, &c), WSAEINVAL);          /* needs a bind */
	bind(x, (void *)&any, sizeof any);
	IS(connectex(x, (void *)&a, sizeof a, "first", 5, &got, &c) || GetLastError() == ERROR_IO_PENDING);
	IS(GetOverlappedResult((HANDLE)x, &c, &got, TRUE) && got == 5);
	IS(!setsockopt(x, SOL_SOCKET, SO_UPDATE_CONNECT_CONTEXT, NULL, 0));
	IS(GetQueuedCompletionStatus(port, &got, &key, &po, 2000) && got == 5 && key == 88 && po == &q && !memcmp(ab, "first", 5));
	names(ab, 128, sizeof a + 16, sizeof a + 16, (void *)&la, &nl, (void *)&ra, &nr);
	IS(la->sin_port == a.sin_port && ra->sin_addr.s_addr == htonl(INADDR_LOOPBACK) && nl == sizeof a);
	IS(!setsockopt(y, SOL_SOCKET, SO_UPDATE_ACCEPT_CONTEXT, (char *)&l, sizeof l));
	/* a file is not a socket that could become a connection */
	HANDLE other = CreateFileW(L"other.tmp", GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE | FILE_FLAG_OVERLAPPED, NULL);
	OVERLAPPED w3 = { 0 };
	IS(!acceptex(l, (SOCKET)other, ab, 0, sizeof a + 16, sizeof a + 16, &got, &w3) && GetLastError() != ERROR_IO_PENDING);
	IS(GetFileType(other) == FILE_TYPE_DISK);
	CloseHandle(other);
	HANDLE file = CreateFileW(L"send.tmp", GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, NULL);
	WriteFile(file, "0123456789", 10, &got, NULL);
	SetFilePointer(file, 4, NULL, FILE_BEGIN);
	TRANSMIT_FILE_BUFFERS tb = { "<", 1, ">", 1 };
	IS(transmit(y, file, 0, 0, NULL, &tb, 0));
	int n = 0, k;
	while (n < 8 && (k = recv(x, b + n, sizeof b - n, 0)) > 0) n += k;
	IS(n == 8 && !memcmp(b, "<456789>", 8));
	/* told at a port, with the number of bytes */
	IS(CreateIoCompletionPort((HANDLE)y, port, 99, 0) == port);
	memset(&q, 0, sizeof q);
	IS(transmit(y, file, 0, 0, &q, &tb, 0) || GetLastError() == ERROR_IO_PENDING);
	IS(GetQueuedCompletionStatus(port, &got, &key, &po, 2000) && got == 12 && key == 99 && po == &q);
	CloseHandle(file);
	closesocket(x);
	closesocket(y);
	closesocket(l);
	CloseHandle(port);
	CloseHandle(o.hEvent);
}

/* a thread asks, ends and is forgotten; the data comes later, and nobody runs its routine */
static WSAOVERLAPPED gone_ov;
static char gone_buf[8];
static DWORD WINAPI asks(void *p) { WSABUF w = { 8, gone_buf }; DWORD f = 0; WSARecv((SOCKET)p, &w, 1, NULL, &f, &gone_ov, routine); return 0; }
static void ended_thread(void)
{
	SOCKET x, y;
	pair(&x, &y);
	told = 0;
	HANDLE t = CreateThread(NULL, 0, asks, (void *)y, 0, NULL);
	IS(WaitForSingleObject(t, 5000) == WAIT_OBJECT_0);
	CloseHandle(t);
	for (int i = 0; i < 20; i++) CloseHandle(CreateThread(NULL, 0, later, (void *)INVALID_SOCKET, 0, NULL));       /* memory is used again */
	Sleep(100);
	send(x, "late", 4, 0);
	for (int i = 0; i < 200 && gone_ov.Internal == STATUS_PENDING; i++) Sleep(10);
	IS(gone_ov.Internal == 0 && gone_ov.InternalHigh == 4 && SleepEx(10, TRUE) == 0 && !told);
	closesocket(x);
	closesocket(y);
}

/* a copy of a socket that was made before the other one listens */
static void copied(void)
{
	WSAPROTOCOL_INFOW info;
	struct sockaddr_in a = { AF_INET, 0, { .s_addr = htonl(INADDR_LOOPBACK) } };
	int n = sizeof a;
	SOCKET l = socket(AF_INET, SOCK_STREAM, 0), d, c, x;
	IS(!WSADuplicateSocketW(l, GetCurrentProcessId(), &info));
	d = WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, &info, 0, WSA_FLAG_OVERLAPPED);
	IS(d != INVALID_SOCKET && setsockopt(d, SOL_SOCKET, SO_KEEPALIVE, (char *)&n, sizeof n) == 0);
	IS(!bind(l, (void *)&a, sizeof a) && !listen(l, 5) && !getsockname(d, (void *)&a, &n));
	WSAEVENT ev = WSACreateEvent();
	IS(!WSAEventSelect(d, ev, FD_ACCEPT));
	c = socket(AF_INET, SOCK_STREAM, 0);
	IS(!connect(c, (void *)&a, sizeof a) && WaitForSingleObject(ev, 5000) == WAIT_OBJECT_0);
	x = accept(d, NULL, NULL);
	IS(x != INVALID_SOCKET);
	closesocket(x);
	closesocket(c);
	closesocket(d);
	closesocket(l);
	/* asked before anything is there: nothing is told until it listens, or connects */
	WSANETWORKEVENTS ne;
	l = socket(AF_INET, SOCK_STREAM, 0);
	c = socket(AF_INET, SOCK_STREAM, 0);
	WSAEVENT ce = WSACreateEvent();
	WSAResetEvent(ev);
	a.sin_port = 0;
	IS(!WSAEventSelect(l, ev, FD_ACCEPT | FD_CLOSE) && !WSAEventSelect(c, ce, FD_CONNECT | FD_READ | FD_CLOSE));
	FILETIME f0, f1, no;
	GetProcessTimes(GetCurrentProcess(), &no, &no, &no, &f0);
	IS(WaitForSingleObject(ev, 200) == WAIT_TIMEOUT && WaitForSingleObject(ce, 0) == WAIT_TIMEOUT);
	GetProcessTimes(GetCurrentProcess(), &no, &no, &no, &f1);
	IS(f1.dwLowDateTime - f0.dwLowDateTime < 500000);               /* it does not go round and round meanwhile */
	IS(!bind(l, (void *)&a, sizeof a) && !listen(l, 5) && !getsockname(l, (void *)&a, &n));
	IS(!connect(c, (void *)&a, sizeof a) || WSAGetLastError() == WSAEWOULDBLOCK);
	IS(WaitForSingleObject(ce, 5000) == WAIT_OBJECT_0 && !WSAEnumNetworkEvents(c, ce, &ne) && ne.lNetworkEvents == FD_CONNECT);
	IS(WaitForSingleObject(ev, 5000) == WAIT_OBJECT_0 && !WSAEnumNetworkEvents(l, ev, &ne) && ne.lNetworkEvents == FD_ACCEPT);
	closesocket(c);
	closesocket(l);
	WSACloseEvent(ce);
	WSACloseEvent(ev);
}

static void names(void)
{
	struct addrinfo h = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *r = NULL;
	char t[64], s[16];
	BYTE six[16];
	struct sockaddr_in a = at(80);
	IS(inet_addr("127.0.0.1") == htonl(INADDR_LOOPBACK) && inet_addr("1.2.3.4.5") == INADDR_NONE && !strcmp(inet_ntoa(a.sin_addr), "127.0.0.1"));
	IS(inet_pton(AF_INET6, "2001:db8::1:0:0:2", six) == 1 && inet_ntop(AF_INET6, six, t, sizeof t) && !strcmp(t, "2001:db8::1:0:0:2"));
	IS(inet_pton(AF_INET, "256.1.1.1", six) == 0 && inet_pton(AF_INET6, "1::2::3", six) == 0);
	IS(!getaddrinfo("127.0.0.1", "8080", &h, &r) && r && ((struct sockaddr_in *)r->ai_addr)->sin_port == htons(8080) && r->ai_socktype == SOCK_STREAM && !r->ai_next);
	freeaddrinfo(r);
	h.ai_flags = AI_NUMERICHOST;
	IS(getaddrinfo("localhost", NULL, &h, &r) == WSAHOST_NOT_FOUND);
	h.ai_flags = AI_PASSIVE;
	IS(!getaddrinfo(NULL, "0", &h, &r) && ((struct sockaddr_in *)r->ai_addr)->sin_addr.s_addr == 0);
	freeaddrinfo(r);
	h.ai_flags = 0;
	IS(!getaddrinfo("localhost", NULL, &h, &r) && ((struct sockaddr_in *)r->ai_addr)->sin_addr.s_addr == htonl(INADDR_LOOPBACK));
	freeaddrinfo(r);
	IS(!getnameinfo((void *)&a, sizeof a, t, sizeof t, s, sizeof s, NI_NUMERICHOST | NI_NUMERICSERV) && !strcmp(t, "127.0.0.1") && !strcmp(s, "80"));
	IS(!gethostname(t, sizeof t) && *t);
	struct hostent *e = gethostbyname("localhost");
	IS(e && e->h_length == 4 && *(DWORD *)e->h_addr_list[0] == htonl(INADDR_LOOPBACK) && !e->h_addr_list[1]);
	IS(getprotobyname("tcp") && getprotobyname("tcp")->p_proto == 6);
}

int main(void)
{
	WSADATA d;
	setvbuf(stdout, NULL, _IONBF, 0);
	before();
	IS(!WSAStartup(MAKEWORD(2, 2), &d) && d.wVersion == 0x202);
	streams();
	datagrams();
	waits();
	overlapped();
	ended_thread();
	copied();
	names();
	IS(!WSACleanup());
	return END("t_sock");
}
