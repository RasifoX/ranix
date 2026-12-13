/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * A pathname unix socket is found by its file, as on Linux, whatever path
 * leads there: bound through a symlinked directory (dbus on Debian 10 binds
 * /var/run/dbus/..., /var/run -> /run), it is reached by the real path, and
 * the other way round, for streams and datagrams. A socket whose file was
 * unlinked answers to no name; a new bind there is the one reached.
 * FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define REAL "/tmp/unixlink-real"
#define LINK "/tmp/unixlink-link"
static int bad;

static struct sockaddr_un addr(const char *p)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	strncpy(a.sun_path, p, sizeof a.sun_path - 1);
	return a;
}
static int bound(int type, const char *p)
{
	int s = socket(AF_UNIX, type, 0);
	struct sockaddr_un a = addr(p);
	if (bind(s, (struct sockaddr *)&a, sizeof a)) { printf("FAIL bind %s: %s\n", p, strerror(errno)); bad = 1; }
	if (type == SOCK_STREAM && listen(s, 4)) { printf("FAIL listen: %s\n", strerror(errno)); bad = 1; }
	return s;
}
static int conn(const char *p)
{
	int c = socket(AF_UNIX, SOCK_STREAM, 0);
	struct sockaddr_un a = addr(p);
	int r = connect(c, (struct sockaddr *)&a, sizeof a);
	int e = errno;
	close(c);
	errno = e;
	return r;
}

int main(void)
{
	unlink(LINK "/s"); unlink(REAL "/s"); unlink(REAL "/d"); unlink(LINK); rmdir(REAL);
	if (mkdir(REAL, 0755) || symlink(REAL, LINK)) { printf("FAIL setup: %s\nFAIL\n", strerror(errno)); return 1; }

	int l = bound(SOCK_STREAM, LINK "/s");            /* bound through the link */
	if (conn(REAL "/s")) { printf("FAIL stream by real path: %s\n", strerror(errno)); bad = 1; }
	if (conn(LINK "/s")) { printf("FAIL stream by bound path: %s\n", strerror(errno)); bad = 1; }

	int d = bound(SOCK_DGRAM, REAL "/d");             /* bound by the real path */
	int c = socket(AF_UNIX, SOCK_DGRAM, 0);
	struct sockaddr_un a = addr(LINK "/d");
	char b[4] = "";
	if (sendto(c, "hi", 2, 0, (struct sockaddr *)&a, sizeof a) != 2) { printf("FAIL dgram by link: %s\n", strerror(errno)); bad = 1; }
	else if (recv(d, b, sizeof b, MSG_DONTWAIT) != 2 || memcmp(b, "hi", 2)) { printf("FAIL dgram not received\n"); bad = 1; }

	unlink(REAL "/s");                                /* the old one has no name now */
	if (conn(LINK "/s") == 0 || errno != ENOENT) { printf("FAIL after unlink: %s\n", strerror(errno)); bad = 1; }
	int l2 = bound(SOCK_STREAM, REAL "/s");
	int cc = socket(AF_UNIX, SOCK_STREAM, 0);
	struct sockaddr_un a2 = addr(LINK "/s");
	if (connect(cc, (struct sockaddr *)&a2, sizeof a2)) { printf("FAIL rebound: %s\n", strerror(errno)); bad = 1; }
	else {
		int got = accept4(l2, NULL, NULL, SOCK_NONBLOCK);
		if (got < 0) { printf("FAIL the new socket did not get it: %s\n", strerror(errno)); bad = 1; } else close(got);
	}
	close(cc); close(l); close(l2); close(d); close(c);
	unlink(REAL "/s"); unlink(REAL "/d"); unlink(LINK); rmdir(REAL);
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
