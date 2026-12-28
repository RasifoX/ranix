/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A sender blocked on a full AF_UNIX datagram receiver is not left there when
 * the receiver goes, as Linux unix_dgram_sendmsg (its restart): sent by name,
 * it looks the name up again, so it reaches a socket bound there by then, else
 * gets ECONNREFUSED; connect()ed, it gets ECONNREFUSED. Ranix kept waiting for
 * room in the closed socket's queue for ever (LTP sendmsg02's clients hung,
 * and kirk with them). Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static struct sockaddr_un sa;
static int fails;
static volatile long res;
static volatile int err_no, done;
static int csock, connected_mode;

static int server(void)
{
	int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
	unlink(sa.sun_path);
	if (bind(fd, (struct sockaddr *)&sa, sizeof sa)) { printf("FAIL bind: %s\n", strerror(errno)); exit(1); }
	return fd;
}

static void fill(int c)
{
	int fl = fcntl(c, F_GETFL);
	fcntl(c, F_SETFL, fl | O_NONBLOCK);
	for (int i = 0; i < 100000; i++) {
		long r = connected_mode ? send(c, "x", 1, 0) : sendto(c, "x", 1, 0, (struct sockaddr *)&sa, sizeof sa);
		if (r < 0) break;
	}
	fcntl(c, F_SETFL, fl);
}

static void *blocked(void *a)
{
	(void)a;
	long r = connected_mode ? send(csock, "late", 4, 0) : sendto(csock, "late", 4, 0, (struct sockaddr *)&sa, sizeof sa);
	err_no = r < 0 ? errno : 0; res = r; done = 1;
	return NULL;
}

static int wait_done(int ms) { for (int i = 0; i < ms / 10 && !done; i++) usleep(10000); return done; }

static void one(const char *name, int conn, int rebind)
{
	connected_mode = conn; done = 0; res = -2;
	int srv = server();
	csock = socket(AF_UNIX, SOCK_DGRAM, 0);
	if (conn && connect(csock, (struct sockaddr *)&sa, sizeof sa)) { printf("FAIL %s: connect: %s\n", name, strerror(errno)); fails++; return; }
	fill(csock);
	pthread_t t;
	pthread_create(&t, NULL, blocked, NULL);
	usleep(200000);
	if (done) { printf("FAIL %s: the send to a full queue did not wait (%ld, %s)\n", name, res, strerror(err_no)); fails++; }
	close(srv);
	int srv2 = rebind ? server() : -1;
	if (!wait_done(3000)) { printf("FAIL %s: the blocked sender still waits 3 s after the receiver closed\n", name); fails++; pthread_cancel(t); }
	else if (rebind) {
		char b[8] = {0};
		long n = recv(srv2, b, sizeof b, MSG_DONTWAIT);
		/* woken at the close, the name may not be bound yet (Linux: refused
		 * then, or no such name between the unlink and the bind), or it is
		 * and the new socket gets it: any of them, never lost */
		int got = res == 4 && n == 4 && !memcmp(b, "late", 4);
		int refused = res == -1 && (err_no == ECONNREFUSED || err_no == ENOENT) && n < 0;
		if (!got && !refused) { printf("FAIL %s: sent %ld (%s), new socket got %ld\n", name, res, strerror(err_no), n); fails++; }
	} else if (res != -1 || err_no != ECONNREFUSED) {
		printf("FAIL %s: %ld (%s), Linux ECONNREFUSED\n", name, res, strerror(err_no)); fails++;
	}
	pthread_join(t, NULL);
	close(csock);
	if (srv2 >= 0) close(srv2);
	unlink(sa.sun_path);
}

int main(int argc, char **argv)
{
	sa.sun_family = AF_UNIX;
	snprintf(sa.sun_path, sizeof sa.sun_path, "%s/dgwake.%d", argc > 1 ? argv[1] : "/tmp", (int)getpid());
	one("by name, receiver closed", 0, 0);
	one("by name, name bound again", 0, 1);
	one("connected, receiver closed", 1, 0);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
