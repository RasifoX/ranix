/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A unix socket's name is its file. Once the file is unlinked, a new socket
 * may bind the same path even while the old one is still open (a thread of
 * the server still blocked in accept() keeps it), and connect() reaches the
 * new one, as on Linux. Ranix kept the old name in its registry: the new bind
 * failed with EADDRINUSE (edition test_desk4, 11-22). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define P "/tmp/unixrebind_t"

static int listener(struct sockaddr_un *a)
{
	int s = socket(AF_UNIX, SOCK_STREAM, 0);
	if (s < 0) return -1;
	if (bind(s, (struct sockaddr *)a, sizeof(*a)) != 0) { printf("FAIL: bind errno %d\n", errno); return -1; }
	if (listen(s, 4) != 0) { printf("FAIL: listen errno %d\n", errno); return -1; }
	return s;
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	struct sockaddr_un a;
	memset(&a, 0, sizeof(a));
	a.sun_family = AF_UNIX;
	strcpy(a.sun_path, P);
	unlink(P);
	int old = listener(&a);
	if (old < 0) return 1;
	if (unlink(P) != 0) { printf("FAIL: unlink errno %d\n", errno); return 1; }
	int neu = listener(&a);                 /* the old socket is still open */
	if (neu < 0) return 1;
	int c = socket(AF_UNIX, SOCK_STREAM, 0);
	if (connect(c, (struct sockaddr *)&a, sizeof(a)) != 0) { printf("FAIL: connect errno %d\n", errno); return 1; }
	fcntl(old, F_SETFL, O_NONBLOCK);
	fcntl(neu, F_SETFL, O_NONBLOCK);
	if (accept(old, NULL, NULL) >= 0) { printf("FAIL: the old socket got the connection\n"); return 1; }
	if (accept(neu, NULL, NULL) < 0) { printf("FAIL: the new socket did not get it, errno %d\n", errno); return 1; }
	close(c);
	close(old);                             /* the old one going does not take the name */
	c = socket(AF_UNIX, SOCK_STREAM, 0);
	if (connect(c, (struct sockaddr *)&a, sizeof(a)) != 0) { printf("FAIL: connect after old close errno %d\n", errno); return 1; }
	close(c);
	close(neu);
	unlink(P);
	printf("OK\n");
	return 0;
}
