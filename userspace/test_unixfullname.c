/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A socket name that fills sun_path. unix(7): sun_path holds 108 bytes and a
 * path of 108 has no NUL after it. Bound that way:
 *  - the file made has exactly those 108 bytes for its path, whatever the
 *    calls before left in memory, and a second bind is EADDRINUSE;
 *  - connect and sendto with the same address reach the socket;
 *  - getsockname and recvfrom give the name back, 2 + 108 + its NUL long.
 * Prints OK, or FAIL lines. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { int e_ = errno; printf("FAIL "); printf(__VA_ARGS__); printf(" (errno %d)\n", e_); fflush(stdout); fails++; } } while (0)

static char dir[64];

/* an address whose path is all of sun_path: dir/ccc... */
static void full(struct sockaddr_un *u, char c)
{
	size_t n = strlen(dir) + 1;
	u->sun_family = AF_UNIX;
	memset(u->sun_path, c, sizeof u->sun_path);
	memcpy(u->sun_path, dir, n - 1);
	u->sun_path[n - 1] = '/';
}

/* dir holds one name: n times c */
static void only(char c, size_t n)
{
	DIR *d = opendir(dir);
	struct dirent *e;
	int seen = 0;
	while (d && (e = readdir(d))) {
		if (e->d_name[0] == '.') continue;
		size_t l = strlen(e->d_name);
		CHECK(l == n && strspn(e->d_name, (char[]){ c, 0 }) == n, "a name of %zu bytes, want %zu", l, n);
		seen++;
	}
	CHECK(seen == 1, "%d names, want 1", seen);
	if (d) closedir(d);
}

static void name_is(const char *what, const struct sockaddr_un *want, const void *got, socklen_t len)
{
	const struct sockaddr_un *g = got;
	CHECK(len == sizeof *want + 1, "%s: length %u, want %zu", what, (unsigned)len, sizeof *want + 1);
	CHECK(!memcmp(g->sun_path, want->sun_path, sizeof want->sun_path), "%s: another name", what);
}

static void one(char c)
{
	struct sockaddr_un u;
	size_t base = sizeof u.sun_path - strlen(dir) - 1;
	char back[256];
	socklen_t l;
	full(&u, c);

	int s = socket(AF_UNIX, SOCK_STREAM, 0), t = socket(AF_UNIX, SOCK_STREAM, 0), k = socket(AF_UNIX, SOCK_STREAM, 0);
	CHECK(bind(s, (void *)&u, sizeof u) == 0, "bind");
	only(c, base);
	CHECK(bind(t, (void *)&u, sizeof u) == -1 && errno == EADDRINUSE, "a second bind");
	memset(back, 0, sizeof back);
	l = sizeof back;
	CHECK(getsockname(s, (void *)back, &l) == 0, "getsockname");
	name_is("getsockname", &u, back, l);
	CHECK(listen(s, 1) == 0, "listen");
	CHECK(connect(k, (void *)&u, sizeof u) == 0, "connect");
	close(s); close(t); close(k);

	char path[PATH_MAX];
	snprintf(path, sizeof path, "%.*s", (int)sizeof u.sun_path, u.sun_path);
	CHECK(unlink(path) == 0, "unlink");

	/* datagrams, sent by name and answered with one */
	s = socket(AF_UNIX, SOCK_DGRAM, 0);
	k = socket(AF_UNIX, SOCK_DGRAM, 0);
	CHECK(bind(s, (void *)&u, sizeof u) == 0, "bind datagram");
	CHECK(sendto(k, "a", 1, 0, (void *)&u, sizeof u) == 1, "sendto");
	CHECK(sendto(s, "b", 1, 0, (void *)&u, sizeof u) == 1, "sendto itself");
	char b;
	CHECK(recv(s, &b, 1, MSG_DONTWAIT) == 1 && b == 'a', "the first datagram");
	memset(back, 0, sizeof back);
	l = sizeof back;
	CHECK(recvfrom(s, &b, 1, MSG_DONTWAIT, (void *)back, &l) == 1 && b == 'b', "the second datagram");
	name_is("recvfrom", &u, back, l);
	close(s); close(k);
	CHECK(unlink(path) == 0, "unlink datagram");
}

int main(void)
{
	snprintf(dir, sizeof dir, "/tmp/unfull.%d", getpid());
	CHECK(mkdir(dir, 0700) == 0, "mkdir");
	for (int i = 0; i < 20 && !fails; i++) one('a' + i % 8);
	rmdir(dir);
	if (!fails) printf("OK\n");
	return fails != 0;
}
