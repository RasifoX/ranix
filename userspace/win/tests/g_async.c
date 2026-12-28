/* SPDX-License-Identifier: EUPL-1.2 */
/* g_async.c: WSAAsyncSelect: a server and a client in one thread, driven by messages only */
#include <winsock2.h>
#include "gtest.h"

enum { M_SOCK = WM_USER + 1 };
static HWND win;
/* the next message about s, or 0 after ms */
static LPARAM next(SOCKET s, DWORD ms)
{
	MSG m;
	for (DWORD t = GetTickCount(); GetTickCount() - t < ms; Sleep(1))
		while (PeekMessageW(&m, win, M_SOCK, M_SOCK, PM_REMOVE)) if (m.wParam == (WPARAM)s) return m.lParam;
	return 0;
}
void start(void)
{
	WSADATA d;
	struct sockaddr_in a = { .sin_family = AF_INET };
	int n = sizeof a, got = 0;
	char b[64];
	LPARAM l;
	win = CreateWindowExW(0, L"Static", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, NULL, NULL);
	CHECK(win && !WSAStartup(MAKEWORD(2, 2), &d));
	SOCKET s = socket(AF_INET, SOCK_STREAM, 0), c = socket(AF_INET, SOCK_STREAM, 0), t;
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	CHECK(!bind(s, (struct sockaddr *)&a, sizeof a) && !getsockname(s, (struct sockaddr *)&a, &n) && !listen(s, 5));
	CHECK(!WSAAsyncSelect(s, win, M_SOCK, FD_ACCEPT) && !WSAAsyncSelect(c, win, M_SOCK, FD_CONNECT | FD_READ | FD_WRITE | FD_CLOSE));
	/* the socket does not wait any more */
	CHECK(connect(c, (struct sockaddr *)&a, sizeof a) == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK);
	l = next(c, 5000);
	CHECK(WSAGETSELECTEVENT(l) == FD_CONNECT && !WSAGETSELECTERROR(l), "%llx ", (long long)l);
	CHECK(next(c, 5000) == FD_WRITE);
	CHECK(next(s, 5000) == FD_ACCEPT);
	t = accept(s, NULL, NULL);
	CHECK(t != INVALID_SOCKET);
	CHECK(!WSAAsyncSelect(t, win, M_SOCK, FD_READ | FD_CLOSE));
	CHECK(recv(c, b, 1, 0) == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK);
	CHECK(send(t, "hello", 5, 0) == 5 && next(c, 5000) == FD_READ);
	/* told once, and again after a read that left something */
	CHECK(!next(c, 100));
	CHECK(recv(c, b, 2, 0) == 2 && next(c, 5000) == FD_READ && recv(c, b, 64, 0) == 3 && !next(c, 100));
	CHECK(send(c, "x", 1, 0) == 1 && next(t, 5000) == FD_READ && recv(t, b, 64, 0) == 1);
	/* the end comes after the data */
	CHECK(send(t, "last", 4, 0) == 4 && !closesocket(t));
	while ((l = next(c, 2000)) == FD_READ) { n = recv(c, b, 3, 0); if (n > 0) got += n; }
	CHECK(got == 4 && WSAGETSELECTEVENT(l) == FD_CLOSE, "%d %llx ", got, (long long)l);
	closesocket(c);
	/* nobody listens: the error is in the message */
	closesocket(s);
	c = socket(AF_INET, SOCK_STREAM, 0);
	WSAAsyncSelect(c, win, M_SOCK, FD_CONNECT);
	connect(c, (struct sockaddr *)&a, sizeof a);
	l = next(c, 5000);
	CHECK(WSAGETSELECTEVENT(l) == FD_CONNECT && WSAGETSELECTERROR(l) == WSAECONNREFUSED, "%llx ", (long long)l);
	/* and 0 ends it */
	CHECK(!WSAAsyncSelect(c, win, 0, 0));
	closesocket(c);
	done("g_async");
}
