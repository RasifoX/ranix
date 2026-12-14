/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Several processes blocked in accept() on one listening socket: each new
 * connection is taken while the others are busy, as systemd-userdbd's
 * workers expect (one worker serving keeps the rest waiting in accept). Four
 * workers accept one connection each and then stay busy; four connections
 * one after another must each get an answer within a second. Unix and TCP
 * listeners. FAIL lines, then OK or FAILED n. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define WORKERS 4
static int fails;

static int listener(int unix_, struct sockaddr_storage *a, socklen_t *al)
{
	int fd = socket(unix_ ? AF_UNIX : AF_INET, SOCK_STREAM, 0);
	memset(a, 0, sizeof *a);
	if (unix_) {
		struct sockaddr_un *u = (struct sockaddr_un *)a;
		u->sun_family = AF_UNIX;
		snprintf(u->sun_path, sizeof u->sun_path, "/tmp/acceptmany.%d", getpid());
		unlink(u->sun_path);
		*al = sizeof *u;
	} else {
		struct sockaddr_in *i = (struct sockaddr_in *)a;
		i->sin_family = AF_INET;
		i->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		*al = sizeof *i;
	}
	if (fd < 0 || bind(fd, (struct sockaddr *)a, *al) || listen(fd, 16)) return -1;
	if (!unix_) getsockname(fd, (struct sockaddr *)a, al);
	return fd;
}

static void run(int unix_)
{
	struct sockaddr_storage a;
	socklen_t al;
	int l = listener(unix_, &a, &al);
	if (l < 0) { printf("FAIL listen (%s) errno %d\n", unix_ ? "unix" : "tcp", errno); fails++; return; }
	pid_t kids[WORKERS];
	for (int i = 0; i < WORKERS; i++) {
		kids[i] = fork();
		if (kids[i] == 0) {
			int c = accept(l, NULL, NULL);
			if (c >= 0) { (void)!write(c, "x", 1); pause(); }   /* busy: never accepts again */
			_exit(0);
		}
	}
	usleep(200000);   /* every worker is in accept() */
	for (int i = 0; i < WORKERS; i++) {
		int c = socket(unix_ ? AF_UNIX : AF_INET, SOCK_STREAM, 0);
		struct pollfd p = { c, POLLIN, 0 };
		char b;
		if (c < 0 || connect(c, (struct sockaddr *)&a, al) || poll(&p, 1, 1000) != 1 || read(c, &b, 1) != 1) {
			printf("FAIL %s connection %d not accepted within 1 s\n", unix_ ? "unix" : "tcp", i + 1);
			fails++;
		}
		if (c >= 0) close(c);
	}
	for (int i = 0; i < WORKERS; i++) { kill(kids[i], SIGKILL); waitpid(kids[i], NULL, 0); }
	close(l);
	if (unix_) unlink(((struct sockaddr_un *)&a)->sun_path);
}

int main(void)
{
	run(1);
	run(0);
	if (fails) { printf("FAILED %d\n", fails); return 1; }
	puts("OK");
	return 0;
}
