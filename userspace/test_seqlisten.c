// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* AF_UNIX SOCK_SEQPACKET with bind, listen, accept and connect, as Linux: a
 * connection that keeps message boundaries. Ranix had it only from socketpair
 * and socket() said EINVAL: the desktop's agent socket and Chromium's IPC fell
 * back or failed (Fjord edition test_agent on Ranix). Three messages of
 * different sizes arrive as three; SO_TYPE says 5 on all three sockets; a
 * stream socket cannot connect to it (EPROTOTYPE); the client's close is EOF. OK. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); return 1; } while (0)

static int type_of(int fd) { int t = -1; socklen_t l = sizeof t; getsockopt(fd, SOL_SOCKET, SO_TYPE, &t, &l); return t; }

int main(void)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	strcpy(a.sun_path, "/tmp/seqpacket-test.sock");
	unlink(a.sun_path);
	int l = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (l < 0) FAIL("socket(AF_UNIX, SOCK_SEQPACKET) errno %d", errno);
	if (bind(l, (struct sockaddr *)&a, sizeof a) || listen(l, 4)) FAIL("bind/listen errno %d", errno);
	int st = socket(AF_UNIX, SOCK_STREAM, 0);
	if (connect(st, (struct sockaddr *)&a, sizeof a) == 0 || errno != EPROTOTYPE)
		FAIL("a stream socket connected to a seqpacket listener (errno %d)", errno);
	close(st);
	int c = socket(AF_UNIX, SOCK_SEQPACKET, 0);
	if (connect(c, (struct sockaddr *)&a, sizeof a)) FAIL("connect errno %d", errno);
	int s = accept(l, NULL, NULL);
	if (s < 0) FAIL("accept errno %d", errno);
	if (type_of(l) != SOCK_SEQPACKET || type_of(c) != SOCK_SEQPACKET || type_of(s) != SOCK_SEQPACKET)
		FAIL("SO_TYPE %d %d %d", type_of(l), type_of(c), type_of(s));
	const char *m[3] = { "a", "a longer second message", "third" };
	for (int i = 0; i < 3; i++) if (send(c, m[i], strlen(m[i]), 0) != (ssize_t)strlen(m[i])) FAIL("send %d", i);
	char b[256];
	for (int i = 0; i < 3; i++) {
		ssize_t n = recv(s, b, sizeof b, 0);
		if (n != (ssize_t)strlen(m[i]) || memcmp(b, m[i], (size_t)n)) FAIL("message %d came as %zd bytes", i, n);
	}
	if (send(s, "reply", 5, 0) != 5 || recv(c, b, sizeof b, 0) != 5) FAIL("reply");
	close(c);
	if (recv(s, b, sizeof b, 0) != 0) FAIL("no EOF after the peer closed");
	close(s); close(l); unlink(a.sun_path);
	puts("OK");
	return 0;
}
