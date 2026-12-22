/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* One end of an AF_UNIX connection closes while the other is in use, as on
 * Linux: a send that meets the close is delivered or fails, both ends may close
 * at once, and a pair made meanwhile starts empty and works. A connection has
 * one peer for life: of two connect()s on one socket one wins, as of a connect()
 * and a listen(), a socket whose peer closed stays connected (EISCONN,
 * getpeername still answers), and an accept() that finds no free descriptor
 * leaves the connection queued. A listener may close while clients connect to
 * it: each is refused or sees its connection end. A socket
 * has one name for life too: of two bind()s one wins, and its close frees all it
 * took. What an end had not read goes with it: descriptors waiting there close at
 * once. With a part's name as argument only that part runs. Prints FAIL lines,
 * then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int fails;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } while (0)

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

/* ── a send meets the close ──────────────────────────────── */

#define MSG 60000   /* long enough to be under way when the close comes */
struct lane {
	int type, fd;              /* the sending end, handed to the sender */
	volatile int turn;         /* odd: the sender has fd, even: it is done with it */
	volatile int sending, stop;
	int odd_errno, stale, broken;
	long rounds;
};

static void *sender(void *arg)
{
	struct lane *l = arg;
	static __thread char b[MSG];
	memset(b, 'm', sizeof b);
	for (;;) {
		while (!(l->turn & 1) && !l->stop) sched_yield();
		if (l->stop) return NULL;
		for (;;) {
			l->sending = 1;
			if (send(l->fd, b, sizeof b, MSG_NOSIGNAL | MSG_DONTWAIT) >= 0 || errno == EAGAIN) continue;
			if (errno != EPIPE && errno != ECONNREFUSED && errno != ECONNRESET && errno != ENOTCONN)
				l->odd_errno = errno;
			break;
		}
		if (l->rounds & 1) close(l->fd);   /* both ends at once, half the time */
		__atomic_add_fetch(&l->turn, 1, __ATOMIC_SEQ_CST);
	}
}

static int quiet(int fd)   /* nothing to read, and not at its end */
{
	char c;
	return recv(fd, &c, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN;
}

static void *closer(void *arg)
{
	struct lane *l = arg;
	unsigned seed = (unsigned)(size_t)arg;
	double end = now() + 1.0;
	while (now() < end) {
		int sv[2], n[2];
		if (socketpair(AF_UNIX, l->type, 0, sv)) { l->broken++; break; }
		l->fd = sv[0];
		l->sending = 0;
		__atomic_add_fetch(&l->turn, 1, __ATOMIC_SEQ_CST);
		while (!l->sending) sched_yield();
		for (volatile int i = rand_r(&seed) % 40000; i > 0; i--) {}
		close(sv[1]);
		int made = socketpair(AF_UNIX, l->type, 0, n) == 0;
		while (l->turn & 1) sched_yield();
		char c = 0;
		if (!made) l->broken++;
		else {
			if (!quiet(n[0]) || !quiet(n[1])) l->stale++;
			else if (send(n[0], "a", 1, MSG_NOSIGNAL) != 1 || recv(n[1], &c, 1, MSG_DONTWAIT) != 1 || c != 'a' ||
				 send(n[1], "b", 1, MSG_NOSIGNAL) != 1 || recv(n[0], &c, 1, MSG_DONTWAIT) != 1 || c != 'b')
				l->broken++;
			close(n[0]);
			close(n[1]);
		}
		if (!(l->rounds & 1)) close(sv[0]);
		l->rounds++;
	}
	l->stop = 1;
	return NULL;
}

static void close_while_sending(int type, const char *name)
{
	struct lane l[2];
	pthread_t t[4];
	memset(l, 0, sizeof l);
	for (int i = 0; i < 2; i++) {
		l[i].type = type;
		pthread_create(&t[2 * i], NULL, sender, &l[i]);
		pthread_create(&t[2 * i + 1], NULL, closer, &l[i]);
	}
	for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
	for (int i = 0; i < 2; i++) {
		if (l[i].stale) FAIL("%s: %d of %ld new pairs did not start empty", name, l[i].stale, l[i].rounds);
		if (l[i].broken) FAIL("%s: %d of %ld new pairs did not work", name, l[i].broken, l[i].rounds);
		if (l[i].odd_errno) FAIL("%s: send: %s", name, strerror(l[i].odd_errno));
	}
}
static void dgram_close(void) { close_while_sending(SOCK_DGRAM, "dgram"); }
static void seqpacket_close(void) { close_while_sending(SOCK_SEQPACKET, "seqpacket"); }
static void stream_close(void) { close_while_sending(SOCK_STREAM, "stream"); }

/* ── one peer for life ───────────────────────────────────── */

static struct sockaddr_un sa = { .sun_family = AF_UNIX };
static socklen_t salen;

static int listener(int type)
{
	snprintf(sa.sun_path + 1, sizeof sa.sun_path - 1, "unixclose.%d", (int)getpid());   /* abstract */
	salen = (socklen_t)(sizeof sa.sun_family + 1 + strlen(sa.sun_path + 1));
	int s = socket(AF_UNIX, type | SOCK_NONBLOCK, 0);
	if (bind(s, (struct sockaddr *)&sa, salen) || listen(s, 16)) { FAIL("listen: %s", strerror(errno)); exit(1); }
	return s;
}

static volatile int go, ready;

/* A race's two threads go at once. They spin only briefly: with two CPUs the
 * one that says go needs one of them. */
static void wait_go(void)
{
	__atomic_add_fetch(&ready, 1, __ATOMIC_SEQ_CST);
	for (int i = 0; !go; i++)
		if (i > 2000) sched_yield();
}

/* round r of a race: 1500 of them, or a second of a slow machine */
static int again(int r)
{
	static double end;
	if (!r) end = now() + 1.0;
	return r < 1500 && now() < end;
}
static int csock, cres[2], cerr[2];
static void *connecting(void *arg)
{
	int i = (int)(size_t)arg;
	wait_go();
	cres[i] = connect(csock, (struct sockaddr *)&sa, salen);
	cerr[i] = errno;
	return NULL;
}

static void two_connects(void)
{
	int ls = listener(SOCK_STREAM), twice = 0, odd = 0;
	for (int r = 0; again(r) && !twice && !odd; r++) {
		pthread_t t[2];
		csock = socket(AF_UNIX, SOCK_STREAM, 0);
		go = ready = 0;
		for (int i = 0; i < 2; i++) pthread_create(&t[i], NULL, connecting, (void *)(size_t)i);
		while (ready < 2) sched_yield();
		go = 1;
		for (int i = 0; i < 2; i++) pthread_join(t[i], NULL);
		int won = (cres[0] == 0) + (cres[1] == 0), got = 0, a;
		while ((a = accept(ls, NULL, NULL)) >= 0) { got++; close(a); }
		if (won != 1 || got != 1) { FAIL("two connects on one socket: %d won, %d arrived (round %d)", won, got, r); twice = 1; }
		for (int i = 0; i < 2; i++)
			if (cres[i] && cerr[i] != EISCONN) { FAIL("the second connect: %s", strerror(cerr[i])); odd = 1; }
		close(csock);
	}
	close(ls);
}

/* one socket, bound, told to listen and to connect at once: it does one of them */
static void *listening(void *arg)
{
	(void)arg;
	wait_go();
	cres[1] = listen(csock, 4);
	cerr[1] = errno;
	return NULL;
}

static void listen_or_connect(void)
{
	int ls = listener(SOCK_STREAM), was = fails;
	for (int r = 0; again(r) && fails == was; r++) {
		struct sockaddr_un own = { .sun_family = AF_UNIX };
		snprintf(own.sun_path + 1, sizeof own.sun_path - 1, "unixclose.own.%d", (int)getpid());
		pthread_t t[2];
		csock = socket(AF_UNIX, SOCK_STREAM, 0);
		if (bind(csock, (struct sockaddr *)&own, (socklen_t)(sizeof own.sun_family + 1 + strlen(own.sun_path + 1)))) FAIL("bind: %s", strerror(errno));
		go = ready = 0;
		pthread_create(&t[0], NULL, connecting, (void *)0);
		pthread_create(&t[1], NULL, listening, NULL);
		while (ready < 2) sched_yield();
		go = 1;
		for (int i = 0; i < 2; i++) pthread_join(t[i], NULL);
		if ((cres[0] == 0) + (cres[1] == 0) != 1) FAIL("connect and listen on one socket: %d and %d (round %d)", cres[0], cres[1], r);
		for (int i = 0; i < 2; i++)
			if (cres[i] && cerr[i] != EINVAL) FAIL("%s, the other was first: %s", i ? "listen" : "connect", strerror(cerr[i]));
		int a = accept(ls, NULL, NULL);
		if ((a >= 0) != (cres[0] == 0)) FAIL("connect said %d, the server got %d", cres[0], a);
		if (a >= 0) close(a);
		close(csock);
	}
	close(ls);
}

/* clients connect to a name whose listener comes and goes */
static volatile int over;
static int cl_odd, cl_deaf;
static long cl_in;
static void *client(void *arg)
{
	(void)arg;
	while (!over) {
		int c = socket(AF_UNIX, SOCK_STREAM, 0);
		if (connect(c, (struct sockaddr *)&sa, salen) == 0) {
			struct pollfd p = { c, POLLIN, 0 };
			char b;
			__atomic_add_fetch(&cl_in, 1, __ATOMIC_RELAXED);
			if (poll(&p, 1, 5000) != 1) __atomic_add_fetch(&cl_deaf, 1, __ATOMIC_RELAXED);
			else {
				ssize_t r = recv(c, &b, 1, MSG_DONTWAIT);   /* its end: 0, or on Linux a reset first */
				if (r > 0 || (r < 0 && errno != ECONNRESET)) cl_odd = r > 0 ? EPROTO : errno;
			}
		} else if (errno != ECONNREFUSED) cl_odd = errno;
		close(c);
	}
	return NULL;
}

static void listener_closes(void)
{
	pthread_t t[3];
	unsigned seed = 1;
	close(listener(SOCK_STREAM));   /* the name the clients use */
	for (int i = 0; i < 3; i++) pthread_create(&t[i], NULL, client, NULL);
	double end = now() + 1.0;
	while (now() < end && fails == 0) {
		int ls = listener(SOCK_STREAM);
		for (volatile int i = rand_r(&seed) % 20000; i > 0; i--) {}
		close(ls);   /* nobody was accepted */
	}
	over = 1;
	for (int i = 0; i < 3; i++) pthread_join(t[i], NULL);
	if (cl_odd) FAIL("a client of a closing listener: %s", strerror(cl_odd));
	if (cl_deaf) FAIL("%d of %ld clients never heard that the listener closed", cl_deaf, cl_in);
	if (!cl_in) FAIL("no client got in");
}

/* ── one name for life ───────────────────────────────────── */

static struct sockaddr_un bname[2];
static socklen_t blen[2];
static int bsock[2];
static void *binding(void *arg)
{
	int i = (int)(size_t)arg;
	wait_go();
	cres[i] = bind(bsock[i], (struct sockaddr *)&bname[i], blen[i]);
	cerr[i] = errno;
	return NULL;
}

/* both bind()s at once; returns how many won, the loser must say lost */
static int bind_race(int lost, const char *what)
{
	pthread_t t[2];
	go = ready = 0;
	for (int i = 0; i < 2; i++) pthread_create(&t[i], NULL, binding, (void *)(size_t)i);
	while (ready < 2) sched_yield();
	go = 1;
	for (int i = 0; i < 2; i++) pthread_join(t[i], NULL);
	for (int i = 0; i < 2; i++)
		if (cres[i] && cerr[i] != lost) FAIL("%s, the second: %s", what, strerror(cerr[i]));
	return (cres[0] == 0) + (cres[1] == 0);
}

static void two_binds(void)
{
	for (int paths = 0; paths < 2; paths++) {
		for (int i = 0; i < 2; i++) {
			memset(&bname[i], 0, sizeof bname[i]);
			bname[i].sun_family = AF_UNIX;
			snprintf(bname[i].sun_path + !paths, sizeof bname[i].sun_path - 1, "%sunixclose.%d.%d", paths ? "/tmp/" : "", (int)getpid(), i);
			blen[i] = paths ? sizeof bname[i] : (socklen_t)(sizeof bname[i].sun_family + 1 + strlen(bname[i].sun_path + 1));
		}
		int was = fails;
		for (int r = 0; again(r) && fails == was; r++) {   /* one socket, two names */
			bsock[0] = bsock[1] = socket(AF_UNIX, SOCK_STREAM, 0);
			int won = bind_race(EINVAL, "two binds on one socket");
			if (won != 1) FAIL("two binds on one socket: %d won (round %d)", won, r);
			close(bsock[0]);
			for (int i = 0; i < 2; i++) {
				if (paths && unlink(bname[i].sun_path) && cres[i] == 0) FAIL("the winner's file: %s", strerror(errno));
				int s = socket(AF_UNIX, SOCK_STREAM, 0);
				if (bind(s, (struct sockaddr *)&bname[i], blen[i])) FAIL("a closed socket's name is still taken: %s", strerror(errno));
				close(s);
				if (paths) unlink(bname[i].sun_path);
			}
		}
	}
	bname[1] = bname[0];
	bname[0].sun_path[0] = bname[1].sun_path[0] = 0;   /* abstract: the name after the first byte */
	blen[0] = blen[1] = (socklen_t)(sizeof bname[0].sun_family + 1 + strlen(bname[0].sun_path + 1));
	int was = fails;
	for (int r = 0; again(r) && fails == was; r++) {   /* one name, two sockets */
		for (int i = 0; i < 2; i++) bsock[i] = socket(AF_UNIX, SOCK_STREAM, 0);
		int won = bind_race(EADDRINUSE, "two sockets, one name");
		if (won != 1) FAIL("two sockets, one name: %d got it (round %d)", won, r);
		for (int i = 0; i < 2; i++) close(bsock[i]);
	}
}

static void after_the_peer(void)
{
	int types[2] = { SOCK_STREAM, SOCK_SEQPACKET };
	for (int i = 0; i < 2; i++) {
		int ls = listener(types[i]), c = socket(AF_UNIX, types[i], 0);
		if (connect(c, (struct sockaddr *)&sa, salen)) { FAIL("connect: %s", strerror(errno)); return; }
		int a = accept(ls, NULL, NULL);
		close(a);
		struct sockaddr_un p;
		socklen_t pl = sizeof p;
		if (getpeername(c, (struct sockaddr *)&p, &pl)) FAIL("getpeername once the peer closed: %s", strerror(errno));
		else if (pl != salen || memcmp(&p, &sa, salen)) FAIL("getpeername once the peer closed: not the listener's name (length %d)", (int)pl);
		if (connect(c, (struct sockaddr *)&sa, salen) == 0 || errno != EISCONN)
			FAIL("connect again once the peer closed: %s", strerror(errno));
		close(c);
		close(ls);
	}
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv)) { FAIL("socketpair"); return; }
	close(sv[1]);
	if (send(sv[0], "x", 1, 0) != -1 || errno != ECONNREFUSED) FAIL("a send to a closed datagram peer: %s", strerror(errno));
	if (send(sv[0], "x", 1, 0) != -1 || errno != ENOTCONN) FAIL("the next one: %s", strerror(errno));
	/* a datagram end may name another, its peer gone or not */
	for (int alive = 0; alive < 2; alive++) {
		int to = socket(AF_UNIX, SOCK_DGRAM, 0);
		char c = 0;
		if (alive) { close(sv[0]); if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv)) { FAIL("socketpair"); return; } }
		snprintf(sa.sun_path + 1, sizeof sa.sun_path - 1, "unixclose.to.%d.%d", (int)getpid(), alive);
		salen = (socklen_t)(sizeof sa.sun_family + 1 + strlen(sa.sun_path + 1));
		if (bind(to, (struct sockaddr *)&sa, salen) || connect(sv[0], (struct sockaddr *)&sa, salen) ||
		    send(sv[0], "n", 1, 0) != 1 || recv(to, &c, 1, MSG_DONTWAIT) != 1 || c != 'n')
			FAIL("a datagram end connected to a name (peer %s): %s", alive ? "open" : "closed", strerror(errno));
		if (alive) { if (!quiet(sv[1])) FAIL("its old peer got the message"); close(sv[1]); }
		close(to);
	}
	close(sv[0]);
}

static void accept_without_room(void)
{
	int types[2] = { SOCK_STREAM, SOCK_SEQPACKET };
	for (int i = 0; i < 2; i++) {
		int ls = listener(types[i]), c = socket(AF_UNIX, types[i], 0);
		char b[4] = "";
		if (connect(c, (struct sockaddr *)&sa, salen) || send(c, "abc", 3, 0) != 3) { FAIL("connect: %s", strerror(errno)); return; }
		struct rlimit was, none;
		getrlimit(RLIMIT_NOFILE, &was);
		none = was;
		none.rlim_cur = (rlim_t)c + 1;   /* every number below is taken or not allowed */
		int fill[64], nf = 0, d;
		while (nf < 64 && (d = dup(0)) >= 0 && d <= c) fill[nf++] = d;
		if (d > c) close(d);
		setrlimit(RLIMIT_NOFILE, &none);
		int a = accept(ls, NULL, NULL);
		if (a != -1 || errno != EMFILE) FAIL("accept with no descriptor free: %d, %s", a, strerror(errno));
		setrlimit(RLIMIT_NOFILE, &was);
		if (a >= 0) close(a);
		a = accept(ls, NULL, NULL);
		if (a < 0) FAIL("accept after one that had no descriptor: %s", strerror(errno));
		else if (recv(a, b, 3, MSG_DONTWAIT) != 3 || memcmp(b, "abc", 3)) FAIL("that connection lost its data");
		if (a >= 0 && (send(a, "d", 1, MSG_NOSIGNAL) != 1 || recv(c, b, 1, MSG_DONTWAIT) != 1)) FAIL("that connection does not answer");
		while (nf) close(fill[--nf]);
		if (a >= 0) close(a);
		close(c);
		close(ls);
	}
}

/* a server that polls its listener hears of a client when it comes, and a
 * socketpair() that can not have both descriptors keeps neither */
static void *late_client(void *arg)
{
	(void)arg;
	usleep(20000);
	if (connect(csock, (struct sockaddr *)&sa, salen)) FAIL("connect: %s", strerror(errno));
	return NULL;
}

static void polled_listener(void)
{
	int ls = listener(SOCK_STREAM);
	double waited = 0;
	for (int i = 0; i < 10; i++) {
		pthread_t t;
		struct pollfd p = { ls, POLLIN, 0 };
		csock = socket(AF_UNIX, SOCK_STREAM, 0);
		pthread_create(&t, NULL, late_client, NULL);
		double t0 = now();
		if (poll(&p, 1, 5000) != 1) FAIL("poll on a listener: no event");
		waited += now() - t0;
		pthread_join(t, NULL);
		close(accept(ls, NULL, NULL));
		close(csock);
	}
	if (waited > 0.6) FAIL("10 clients, each 20 ms after the poll: heard of in %.0f ms", waited * 1000);
	close(ls);
}

static void pair_without_room(void)
{
	struct rlimit was, one;
	int sv[2], d = dup(0);   /* the lowest free number */
	close(d);
	getrlimit(RLIMIT_NOFILE, &was);
	one = was;
	one.rlim_cur = (rlim_t)d + 1;
	setrlimit(RLIMIT_NOFILE, &one);
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != -1 || errno != EMFILE) FAIL("a pair with one descriptor free: %s", strerror(errno));
	int again = dup(0);
	if (again != d) FAIL("a failed socketpair kept descriptor %d (dup: %d)", d, again);
	setrlimit(RLIMIT_NOFILE, &was);
}

/* ── what it had not read ────────────────────────────────── */

static void unread_descriptors(void)
{
	int types[3] = { SOCK_STREAM, SOCK_DGRAM, SOCK_SEQPACKET };
	for (int i = 0; i < 3; i++) {
		int sv[2], p[2];
		char c = 'x', cb[CMSG_SPACE(sizeof(int))];
		if (socketpair(AF_UNIX, types[i], 0, sv) || pipe2(p, O_NONBLOCK)) { FAIL("setup"); return; }
		struct iovec v = { &c, 1 };
		struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof cb };
		struct cmsghdr *h = CMSG_FIRSTHDR(&m);
		h->cmsg_level = SOL_SOCKET;
		h->cmsg_type = SCM_RIGHTS;
		h->cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(h), &p[1], sizeof(int));
		if (sendmsg(sv[0], &m, 0) != 1) FAIL("sendmsg: %s", strerror(errno));
		close(p[1]);
		if (read(p[0], &c, 1) != -1 || errno != EAGAIN) FAIL("the passed end closed too early");
		close(sv[1]);   /* unread: the last writer goes with it, sv[0] still open */
		if (read(p[0], &c, 1) != 0) FAIL("type %d: a descriptor outlives the queue it waited in: %s", types[i], strerror(errno));
		close(p[0]);
		close(sv[0]);
	}
}

/* each part on its own: one that hangs or dies does not hide the rest */
static void part(const char *name, void (*fn)(void))
{
	fflush(stdout);
	pid_t p = fork();
	if (!p) {
		fails = 0;
		alarm(20);
		fn();
		fflush(stdout);
		_exit(fails != 0);
	}
	int st = 0;
	waitpid(p, &st, 0);
	if (WIFSIGNALED(st)) FAIL("%s: %s", name, WTERMSIG(st) == SIGALRM ? "hangs" : strsignal(WTERMSIG(st)));
	else if (WEXITSTATUS(st)) fails++;
}

int main(int argc, char **argv)
{
	static const struct { const char *name; void (*fn)(void); } parts[] = {
		{ "unread descriptors", unread_descriptors },
		{ "accept without room", accept_without_room },
		{ "after the peer", after_the_peer },
		{ "two connects", two_connects },
		{ "listen or connect", listen_or_connect },
		{ "two binds", two_binds },
		{ "polled listener", polled_listener },
		{ "pair without room", pair_without_room },
		{ "listener closes", listener_closes },
		{ "stream", stream_close },
		{ "seqpacket", seqpacket_close },
		{ "dgram", dgram_close },
	};
	const int n = sizeof parts / sizeof parts[0];
	int one = -1;
	for (int i = 0; i < n; i++)
		if (argc > 1 && !strcmp(argv[1], parts[i].name)) one = i;
	for (int i = 0; i < n; i++)
		if (one < 0 || one == i) part(parts[i].name, parts[i].fn);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
