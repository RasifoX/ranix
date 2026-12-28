/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * sock.c: overlapped requests on sockets. Each is tried at once; what has to
 * wait stands in the queue of its socket and a helper thread (epoll) goes on
 * with it.
 */
#include "standin.h"
#include "rxsock.h"
#include <fcntl.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <netinet/in.h>

#define MAXBUFS 64
#define AF_INET6_WIN 23
#define OP_FIRST 100                    /* an accepted connection waits for its first bytes */
#define MOVED ((NTSTATUS)0x7fffffff)    /* the request now stands in another queue */

struct sreq {
	struct sreq *next;
	struct object *ob;              /* the socket that was asked: its port, its event */
	struct object *accept;          /* counted, like ob */
	HANDLE event;
	void *apc, *ctx;
	struct thread *thread;
	IO_STATUS_BLOCK *io;
	int op, flags;
	bool started;                   /* connect() was called */
	struct iovec iov[MAXBUFS];
	int niov;
	uint64_t done;
	void *name;
	int32_t *namelen;
	uint32_t *flags_out;
	struct sockaddr_storage to;
	socklen_t tolen;
	uint32_t first, local_size, remote_size;
	char *base;
	NTSTATUS result;
};

struct sock {
	struct object *ob;
	uint64_t id;
	struct sock *hash;
	struct sreq *q[2], **tail[2];   /* 0: receive and accept, 1: send and connect */
	bool registered;
};

static pthread_mutex_t slock = PTHREAD_MUTEX_INITIALIZER;
static struct sock *table[256];
static uint64_t nextid = 1;
static int ep = -1;

/* what Linux says, as the status Windows documents for the same trouble */
static NTSTATUS sock_status(int e)
{
	switch (e) {
	case ECONNRESET: case EPIPE: return (NTSTATUS)0xC000020D;
	case ECONNABORTED: return (NTSTATUS)0xC0000241;
	case ECONNREFUSED: return (NTSTATUS)0xC0000236;
	case ETIMEDOUT: return (NTSTATUS)0xC00000B5;
	case ENETUNREACH: case ENETDOWN: return (NTSTATUS)0xC000023C;
	case EHOSTUNREACH: case EHOSTDOWN: return (NTSTATUS)0xC000023D;
	case ENOTCONN: return (NTSTATUS)0xC0000140;
	case EADDRINUSE: return (NTSTATUS)0xC000020A;
	case EADDRNOTAVAIL: return (NTSTATUS)0xC0000207;
	case EISCONN: return (NTSTATUS)0xC000023B;
	case EMSGSIZE: return STATUS_BUFFER_OVERFLOW;
	default: return errno_status(e);
	}
}

static void family_out(void *a) { uint16_t *f = a; if (*f == AF_INET6) *f = AF_INET6_WIN; }
static void family_in(void *a) { uint16_t *f = a; if (*f == AF_INET6_WIN) *f = AF_INET6; }

static bool is_stream(int fd)
{
	int t = 0;
	socklen_t n = sizeof t;
	return !getsockopt(fd, SOL_SOCKET, SO_TYPE, &t, &n) && t == SOCK_STREAM;
}

static uint64_t total(const struct sreq *r)
{
	uint64_t n = 0;
	for (int i = 0; i < r->niov; i++) n += r->iov[i].iov_len;
	return n;
}

static void advance(struct sreq *r, size_t n)
{
	r->done += n;
	for (int i = 0; i < r->niov && n; i++) {
		size_t k = n < r->iov[i].iov_len ? n : r->iov[i].iov_len;
		r->iov[i].iov_base = (char *)r->iov[i].iov_base + k;
		r->iov[i].iov_len -= k;
		n -= k;
	}
}

static NTSTATUS try_recv(int fd, struct sreq *r)
{
	struct sockaddr_storage from;
	struct msghdr m = { .msg_name = r->name ? &from : NULL, .msg_namelen = r->name ? sizeof from : 0, .msg_iov = r->iov, .msg_iovlen = r->niov };
	bool stream = is_stream(fd);
	ssize_t n;
	if (stream && !total(r)) {              /* nothing asked for: tells that something is there */
		char c;
		do n = recv(fd, &c, 1, MSG_PEEK | MSG_DONTWAIT); while (n < 0 && errno == EINTR);
		return n >= 0 ? STATUS_SUCCESS : errno == EAGAIN ? STATUS_PENDING : sock_status(errno);
	}
	for (;;) {
		do n = recvmsg(fd, &m, (r->flags & ~MSG_WAITALL) | MSG_DONTWAIT); while (n < 0 && errno == EINTR);
		if (n < 0) return errno == EAGAIN ? STATUS_PENDING : sock_status(errno);
		if (r->flags & MSG_PEEK) r->done = n; else advance(r, n);
		if (!stream || !(r->flags & MSG_WAITALL) || (r->flags & MSG_PEEK) || !n || !total(r)) break;
	}
	if (r->name) {
		family_out(&from);
		int32_t room = r->namelen && *r->namelen > 0 ? *r->namelen : 0;
		memcpy(r->name, &from, (int)m.msg_namelen < room ? (int)m.msg_namelen : room);
		if (r->namelen) *r->namelen = m.msg_namelen;
	}
	if (r->flags_out) *r->flags_out = 0;
	return m.msg_flags & MSG_TRUNC && !stream ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
}

static NTSTATUS try_send(int fd, struct sreq *r)
{
	for (;;) {
		struct msghdr m = { .msg_name = r->tolen ? &r->to : NULL, .msg_namelen = r->tolen, .msg_iov = r->iov, .msg_iovlen = r->niov };
		ssize_t n = sendmsg(fd, &m, r->flags | MSG_DONTWAIT | MSG_NOSIGNAL);
		if (n < 0 && errno == EINTR) continue;
		if (n < 0) return errno == EAGAIN ? STATUS_PENDING : sock_status(errno);
		advance(r, n);
		if (!total(r) || !is_stream(fd)) return STATUS_SUCCESS;
	}
}

static void put_sockname(char *at, uint32_t room, int fd, int (*get)(int, struct sockaddr *, socklen_t *))
{
	union { struct sockaddr_storage s; struct sockaddr a; } u;
	RTX_SOCKNAME n;
	socklen_t len = sizeof u;
	memset(&n, 0, sizeof n);
	if (!get(fd, &u.a, &len) && len <= sizeof n.addr) { family_out(&u); n.len = len; memcpy(n.addr, &u, len); }
	memcpy(at, &n, room < sizeof n ? room : sizeof n);
}

static struct sock *sock_of(struct object *ob);
static void enqueue(struct sock *s, int which, struct sreq *r);
static void arm(struct sock *s);

static NTSTATUS try_accept(int fd, struct sreq *r)
{
	int n;
	do n = accept4(fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC); while (n < 0 && (errno == EINTR || errno == ECONNABORTED));
	if (n < 0) return errno == EAGAIN ? STATUS_PENDING : sock_status(errno);
	int to = r->accept->file.fd;
	put_sockname(r->base + r->first, r->local_size, n, getsockname);
	put_sockname(r->base + r->first + r->local_size, r->remote_size, n, getpeername);
	if (dup3(n, to, O_CLOEXEC) < 0) { int e = errno; close(n); return sock_status(e); }
	close(n);
	if (!r->first) return STATUS_SUCCESS;
	r->op = OP_FIRST;
	r->iov[0] = (struct iovec){ r->base, r->first };
	r->niov = 1;
	NTSTATUS st = try_recv(to, r);
	if (st != STATUS_PENDING) return st;
	struct sock *s = sock_of(r->accept);
	enqueue(s, 0, r);
	arm(s);
	return MOVED;
}

static NTSTATUS try_connect(int fd, struct sreq *r)
{
	if (!r->started) {
		r->started = true;
		if (connect(fd, (struct sockaddr *)&r->to, r->tolen)) {
			if (errno == EINPROGRESS || errno == EINTR) return STATUS_PENDING;
			return sock_status(errno);
		}
	} else {
		struct pollfd p = { fd, POLLOUT, 0 };
		int e = 0;
		socklen_t n = sizeof e;
		if (poll(&p, 1, 0) <= 0) return STATUS_PENDING;
		getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &n);
		if (e) return sock_status(e);
	}
	if (total(r)) { r->op = RTX_SOCK_SEND; r->tolen = 0; return try_send(fd, r); }
	return STATUS_SUCCESS;
}

/* STATUS_PENDING when it has to wait; slock is held */
static NTSTATUS attempt(int fd, struct sreq *r)
{
	switch (r->op) {
	case RTX_SOCK_RECV: case OP_FIRST: return try_recv(fd, r);
	case RTX_SOCK_SEND: return try_send(fd, r);
	case RTX_SOCK_ACCEPT: return try_accept(fd, r);
	default: return try_connect(fd, r);
	}
}

static struct sock *sock_of(struct object *ob)
{
	struct sock *s = ob->file.sock;
	if (s) return s;
	s = calloc(1, sizeof *s);
	if (!s) die("out of memory");
	s->ob = ob;
	s->id = nextid++;
	s->tail[0] = &s->q[0];
	s->tail[1] = &s->q[1];
	s->hash = table[s->id & 255];
	table[s->id & 255] = s;
	return ob->file.sock = s;
}

static void enqueue(struct sock *s, int which, struct sreq *r)
{
	r->next = NULL;
	*s->tail[which] = r;
	s->tail[which] = &r->next;
}

static void *helper(void *arg);

static void arm(struct sock *s)
{
	struct epoll_event e = { .events = EPOLLONESHOT | (s->q[0] ? EPOLLIN | EPOLLRDHUP : 0) | (s->q[1] ? EPOLLOUT : 0), .data.u64 = s->id };
	if (ep < 0) {
		pthread_t t;
		sigset_t all, old;
		ep = epoll_create1(EPOLL_CLOEXEC);
		if (ep < 0) die("epoll: %s", strerror(errno));
		sigfillset(&all);
		pthread_sigmask(SIG_BLOCK, &all, &old);
		if (pthread_create(&t, NULL, helper, NULL)) die("no thread for sockets");
		pthread_detach(t);
		pthread_sigmask(SIG_SETMASK, &old, NULL);
	}
	if (epoll_ctl(ep, s->registered ? EPOLL_CTL_MOD : EPOLL_CTL_ADD, s->ob->file.fd, &e)) {
		/* the descriptor became another socket (accept), or is one we know from before */
		if (epoll_ctl(ep, s->registered ? EPOLL_CTL_ADD : EPOLL_CTL_MOD, s->ob->file.fd, &e)) trace("epoll: %s", strerror(errno));
	}
	s->registered = true;
}

static void free_req(struct sreq *r)
{
	ob_put(r->ob);
	if (r->accept) ob_put(r->accept);
	ob_put(r->thread->ob);
	free(r);
}

static void finish_all(struct sreq *done)
{
	for (struct sreq *r = done, *next; r; r = next) {
		next = r->next;
		io_complete(r->ob, r->event, r->apc, r->ctx, r->thread, r->io, r->result, r->result < 0 && r->result != STATUS_BUFFER_OVERFLOW ? 0 : r->done, true);
		free_req(r);
	}
}

static void *helper(void *arg)
{
	(void)arg;
	for (;;) {
		struct epoll_event ev[64];
		int n = epoll_wait(ep, ev, 64, -1);
		for (int i = 0; i < n; i++) {
			struct sreq *done = NULL, **t = &done;
			mutex_lock(&slock);
			struct sock *s = table[ev[i].data.u64 & 255];
			while (s && s->id != ev[i].data.u64) s = s->hash;
			for (int w = 0; s && w < 2; w++)
				while (s->q[w]) {
					struct sreq *r = s->q[w];
					NTSTATUS st;
					/* out of the queue first: an accept may go into another one */
					s->q[w] = r->next;
					if (!r->next) s->tail[w] = &s->q[w];
					st = attempt(s->ob->file.fd, r);
					if (st == MOVED) continue;
					if (st == STATUS_PENDING) {
						r->next = s->q[w];
						if (!s->q[w]) s->tail[w] = &r->next;
						s->q[w] = r;
						break;
					}
					r->result = st;
					r->next = NULL;
					*t = r;
					t = &r->next;
				}
			if (s && (s->q[0] || s->q[1])) arm(s);
			mutex_unlock(&slock);
			finish_all(done);
		}
	}
	return NULL;
}

static NTSTATUS submit(struct sreq *r)
{
	int which = r->op == RTX_SOCK_SEND || r->op == RTX_SOCK_CONNECT;
	struct object *ob = r->ob;
	r->io->Status = STATUS_PENDING;
	lock();
	ob->signalled = 0;
	unlock();
	mutex_lock(&slock);
	struct sock *s = sock_of(ob);
	NTSTATUS st = s->q[which] ? STATUS_PENDING : attempt(ob->file.fd, r);
	if (st == STATUS_PENDING) { enqueue(s, which, r); arm(s); }
	mutex_unlock(&slock);
	if (st == STATUS_PENDING || st == MOVED) return STATUS_PENDING;
	if (st < 0 && st != STATUS_BUFFER_OVERFLOW) { r->io->Status = st; io_info(r->io, 0); }
	else io_complete(ob, r->event, r->apc, r->ctx, r->thread, r->io, st, r->done, false);
	free_req(r);
	return st;
}

static struct sreq *request(struct object *ob, int op, HANDLE event, void *apc, void *ctx, IO_STATUS_BLOCK *io)
{
	struct sreq *r = calloc(1, sizeof *r);
	if (!r) return NULL;
	ob_get(ob);
	r->ob = ob;
	r->op = op;
	r->event = event;
	r->apc = apc;
	r->ctx = ctx;
	r->thread = self;                       /* counted: it may end before the request */
	ob_get(self->ob);
	r->io = io;
	return r;
}

/* ReadFile and WriteFile on a socket */
NTSTATUS sock_rw(struct object *ob, bool write, HANDLE event, void *apcctx, void *apc, IO_STATUS_BLOCK *io, void *buf, uint32_t len)
{
	struct sreq *r = request(ob, write ? RTX_SOCK_SEND : RTX_SOCK_RECV, event, apc, apcctx, io);
	if (!r) return STATUS_NO_MEMORY;
	r->iov[0] = (struct iovec){ buf, len };
	r->niov = 1;
	return submit(r);
}

NTSTATUS sock_control(struct object *ob, HANDLE event, void *apc, void *apcctx, IO_STATUS_BLOCK *io, const void *in, uint32_t inlen)
{
	const RTX_SOCKET_IO *q = in;
	if (inlen < sizeof *q || q->size < sizeof *q || q->op < RTX_SOCK_RECV || q->op > RTX_SOCK_CONNECT || q->nbufs > MAXBUFS || q->name_size > sizeof(struct sockaddr_storage))
		return STATUS_INVALID_PARAMETER;
	if (q->op == RTX_SOCK_ACCEPT && !q->nbufs) return STATUS_INVALID_PARAMETER;
	struct sreq *r = request(ob, q->op, event, apc, apcctx, io);
	if (!r) return STATUS_NO_MEMORY;
	r->flags = q->flags;
	if (q->op == RTX_SOCK_ACCEPT) {
		NTSTATUS st = ob_ref(q->accept, OB_FILE, &r->accept);
		if (st) { r->accept = NULL; free_req(r); return st; }
		if (!r->accept->file.issock || r->accept == ob) { free_req(r); return STATUS_INVALID_PARAMETER; }
		r->base = q->bufs[0].buf;
		r->first = q->first;
		r->local_size = q->local_size;
		r->remote_size = q->remote_size;
	} else {
		for (uint32_t i = 0; i < q->nbufs; i++) r->iov[i] = (struct iovec){ q->bufs[i].buf, q->bufs[i].len };
		r->niov = q->nbufs;
		if (q->op == RTX_SOCK_RECV) { r->name = q->name; r->namelen = q->namelen; r->flags_out = q->flags_out; }
		else if (q->name) { memcpy(&r->to, q->name, q->name_size); family_in(&r->to); r->tolen = q->name_size; }
		if (q->op == RTX_SOCK_SEND && !q->nbufs) r->done = q->first;
	}
	return submit(r);
}

/* io = NULL: everything */
bool sock_cancel(struct object *ob, IO_STATUS_BLOCK *io)
{
	struct sreq *done = NULL;
	mutex_lock(&slock);
	/* an accept that waits for data stands with the new socket, so all of them are looked at */
	for (int h = 0; h < 256; h++)
		for (struct sock *s = table[h]; s; s = s->hash)
			for (int w = 0; w < 2; w++) {
				struct sreq **p = &s->q[w], *r;
				while ((r = *p)) {
					if (r->ob != ob || (io && r->io != io)) { p = &r->next; continue; }
					*p = r->next;
					r->next = done;
					r->result = STATUS_CANCELLED;
					done = r;
				}
				s->tail[w] = p;
			}
	mutex_unlock(&slock);
	bool any = done;
	finish_all(done);
	return any;
}

void sock_close(struct file *f)
{
	struct sock *s = f->sock;
	mutex_lock(&slock);
	struct sock **p = &table[s->id & 255];
	while (*p != s) p = &(*p)->hash;
	*p = s->hash;
	if (s->registered) epoll_ctl(ep, EPOLL_CTL_DEL, f->fd, NULL);
	mutex_unlock(&slock);
	free(s);
	f->sock = NULL;
}
