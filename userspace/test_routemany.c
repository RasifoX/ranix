/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* An ordinary user's network namespace with many devices, each with an address: each has
 * its route, and the machine's own next device gets one too. Linux passes. */
#include "nlink.h"

#define MANY 150

static int routes(const char *prefix)   /* lines of /proc/net/route for devices of that name */
{
	char line[256];
	int n = 0;
	FILE *f = fopen("/proc/thread-self/net/route", "r");
	if (!f) f = fopen("/proc/net/route", "r");
	while (f && fgets(line, sizeof line, f)) n += !strncmp(line, prefix, strlen(prefix));
	if (f) fclose(f);
	return n;
}

static int add(const char *name, const char *ip)
{
	int e = make("dummy", name, 0, -1);
	if (!e) e = address(name, ip);
	return e ? e : change(name, RTM_SETLINK, 0, 0, 1);
}

static int user(int up, int go)
{
	char name[16], ip[32], c;
	int e;
	if (setgid(1000) || setuid(1000) || unshare(CLONE_NEWUSER | CLONE_NEWNET)) return 9;
	for (int i = 0; i < MANY; i++) {
		snprintf(name, sizeof name, "many%d", i);
		snprintf(ip, sizeof ip, "10.%d.%d.1", 100 + i / 100, i % 100);
		if ((e = add(name, ip))) { printf("FAIL %s: %s\n", name, strerror(e)); return 1; }
	}
	e = routes("many");
	if (e != MANY) { printf("FAIL %d routes for %d devices\n", e, MANY); return 1; }
	if (write(up, "k", 1) != 1 || read(go, &c, 1) != 1) return 8;
	for (int i = 0; i < MANY; i += 2) {
		snprintf(name, sizeof name, "many%d", i);
		if ((e = change(name, RTM_DELLINK, 0, 0, 0))) { printf("FAIL removing %s: %s\n", name, strerror(e)); return 1; }
	}
	e = routes("many");
	if (e != MANY / 2) { printf("FAIL %d routes for %d devices left\n", e, MANY / 2); return 1; }
	return 0;
}

int main(void)
{
	int up[2], go[2], s, e;
	char c;
	if (pipe(up) || pipe(go)) return 1;
	fflush(stdout);
	pid_t p = fork();
	if (!p) { close(up[0]); close(go[1]); s = user(up[1], go[0]); fflush(stdout); _exit(s); }
	close(up[1]); close(go[0]);
	if (read(up[0], &c, 1) == 1) {
		CHECK(!(e = add("own0", "10.99.0.1")), "the machine's own: %s", strerror(e));
		CHECK(routes("own0") == 1, "the machine's own device has no route");
		CHECK(routes("many") == 0, "the other namespace's routes are here");
		change("own0", RTM_DELLINK, 0, 0, 0);
		CHECK(write(go[1], "g", 1) == 1, "pipe");
	}
	waitpid(p, &s, 0);
	CHECK(!s, "the user's namespace: %x", s);
	if (!bad) printf("OK test_routemany\n");
	return bad != 0;
}
