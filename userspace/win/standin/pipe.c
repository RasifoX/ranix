/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * pipe.c: named pipes inside the process, over socket pairs. A request that
 * cannot finish at once is left with a helper thread (poll), as overlapped
 * I/O needs.
 */
#include "standin.h"
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

void apc_queue(struct thread *t, void *routine, void *a1, void *a2, void *a3);

struct pipe_name;

struct pipe_end {
	struct object *ob;              /* the file object, not counted */
	struct pipe_name *name;
	struct pipe_end *peer, *next;
	bool server, message, nonblock;
	int state;                      /* 1 disconnected, 2 listening, 3 connected, 4 closing */
};

struct pipe_name {
	struct pipe_name *next;
	char *name;
	struct pipe_end *ends;          /* server ends */
	uint32_t max, count, type;
};

struct request {
	struct request *next;
	struct object *ob;
	int op;                         /* 0 read, 1 write, 2 listen */
	HANDLE event;
	void *apc, *ctx;
	struct thread *thread;
	IO_STATUS_BLOCK *io;
	char *buf;
	uint32_t len, done;
	bool cancel;
};

static struct pipe_name *names;
static struct request *requests;
static pthread_mutex_t plock = PTHREAD_MUTEX_INITIALIZER;
static int wakefd = -1;

static struct pipe_name *find_name(const char *n)
{
	struct pipe_name *p = names;
	while (p && strcasecmp(p->name, n)) p = p->next;
	return p;
}

/* status of a read that got n bytes (or an errno) */
static NTSTATUS rw_status(struct pipe_end *e, ssize_t n, int err, bool write)
{
	if (n > 0 || (!n && write)) return STATUS_SUCCESS;
	if (!n) return e->state == 1 ? STATUS_PIPE_DISCONNECTED : STATUS_PIPE_BROKEN;
	if (err == EPIPE || err == ECONNRESET || err == ENOTCONN) return write ? STATUS_PIPE_CLOSING : STATUS_PIPE_BROKEN;
	return errno_status(err);
}

NTSTATUS io_complete(struct object *ob, HANDLE event, void *apc, void *ctx, struct thread *t, IO_STATUS_BLOCK *io, NTSTATUS st, uint64_t info, bool late)
{
	struct file *f = &ob->file;
	io_info(io, info);
	__atomic_store_n(&io->Status, st, __ATOMIC_RELEASE);
	struct object *e = NULL;
	if (event) ob_ref((HANDLE)((uintptr_t)event & ~1ul), OB_EVENT, &e);
	lock();
	ob->signalled = 1;
	ob_signal(ob);
	if (e) event_set(e);
	if (f->port && ctx && !apc && !((uintptr_t)event & 1) && (late || !(f->portflags & 1))) iocp_post(f->port, f->portkey, ctx, st, info);
	unlock();
	if (e) ob_put(e);
	if (apc) apc_queue(t, apc, ctx, io, NULL);
	return st;
}

static NTSTATUS complete(struct request *r, NTSTATUS st, uint64_t info, bool late)
{
	return io_complete(r->ob, r->event, r->apc, r->ctx, r->thread, r->io, st, info, late);
}

/* one attempt; STATUS_PENDING when it must wait */
static NTSTATUS attempt(struct request *r, uint64_t *info)
{
	struct pipe_end *e = r->ob->file.pipe;
	*info = 0;
	if (r->op == 2) return e->state == 3 ? STATUS_SUCCESS : e->state == 2 ? STATUS_PENDING : STATUS_PIPE_BROKEN;
	if (e->state == 1) return STATUS_PIPE_DISCONNECTED;
	if (e->state == 2) return STATUS_PIPE_LISTENING;
	ssize_t n;
	if (r->op == 0) {
		struct iovec v = { r->buf, r->len };
		struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1 };
		do n = recvmsg(r->ob->file.fd, &m, MSG_DONTWAIT); while (n < 0 && errno == EINTR);
		if (n < 0 && errno == EAGAIN) return STATUS_PENDING;
		*info = n > 0 ? n : 0;
		return rw_status(e, n, errno, false);
	}
	do {
		n = send(r->ob->file.fd, r->buf + r->done, r->len - r->done, MSG_DONTWAIT | MSG_NOSIGNAL);
		if (n > 0) r->done += n;
	} while ((n > 0 && r->done < r->len) || (n < 0 && errno == EINTR));
	if (n < 0 && errno == EAGAIN) return STATUS_PENDING;
	*info = r->done;
	return rw_status(e, n, errno, true);
}

static void *helper(void *arg)
{
	(void)arg;
	for (;;) {
		struct pollfd p[256];
		struct request *of[256], *done = NULL;
		int n = 1;
		p[0] = (struct pollfd){ wakefd, POLLIN, 0 };
		mutex_lock(&plock);
		for (struct request *r = requests; r && n < 256; r = r->next) {
			if (r->op == 2) continue;
			of[n] = r;
			p[n++] = (struct pollfd){ r->ob->file.fd, r->op ? POLLOUT : POLLIN, 0 };
		}
		(void)of;
		mutex_unlock(&plock);
		poll(p, n, -1);
		uint64_t v;
		if (p[0].revents && read(wakefd, &v, 8) < 0) continue;
		mutex_lock(&plock);
		for (struct request **q = &requests, *r; (r = *q); ) {
			uint64_t info = 0;
			NTSTATUS st = r->cancel ? STATUS_CANCELLED : attempt(r, &info);
			if (st == STATUS_PENDING) { q = &r->next; continue; }
			*q = r->next;
			r->next = done;
			done = r;
			r->done = info;
			r->op = st;
		}
		mutex_unlock(&plock);
		for (struct request *r = done, *next; r; r = next) {
			next = r->next;
			complete(r, r->op, r->done, true);
			ob_put(r->ob);
			ob_put(r->thread->ob);
			free(r);
		}
	}
	return NULL;
}

static void wake_helper(void)
{
	uint64_t one = 1;
	if (wakefd < 0) {
		pthread_t t;
		sigset_t all, old;
		wakefd = eventfd(0, EFD_CLOEXEC);
		sigfillset(&all);
		pthread_sigmask(SIG_BLOCK, &all, &old);
		pthread_create(&t, NULL, helper, NULL);
		pthread_detach(t);
		pthread_sigmask(SIG_SETMASK, &old, NULL);
	}
	if (write(wakefd, &one, 8) < 0) return;
}

static NTSTATUS submit(struct object *ob, int op, HANDLE event, void *apc, void *ctx, IO_STATUS_BLOCK *io, void *buf, uint32_t len)
{
	struct request r = { .ob = ob, .op = op, .event = event, .apc = apc, .ctx = ctx, .thread = self, .io = io, .buf = buf, .len = len };
	uint64_t info;
	bool sync = ob->file.sync;
	io->Status = STATUS_PENDING;
	lock();
	ob->signalled = 0;
	unlock();
	mutex_lock(&plock);
	NTSTATUS st = attempt(&r, &info);
	while (st == STATUS_PENDING && sync && !ob->file.pipe->nonblock) {
		mutex_unlock(&plock);
		if (op == 2) usleep(500);
		else { struct pollfd p = { ob->file.fd, op ? POLLOUT : POLLIN, 0 }; self->in_wait = self->idle = 1; poll(&p, 1, 1000); self->in_wait = self->idle = 0; suspend_point(); }
		mutex_lock(&plock);
		st = attempt(&r, &info);
	}
	if (st == STATUS_PENDING && ob->file.pipe->nonblock) st = op ? STATUS_SUCCESS : (NTSTATUS)0xC00000D9;     /* pipe empty */
	if (st == STATUS_PENDING) {
		struct request *q = malloc(sizeof *q), **t = &requests;
		*q = r;
		ob_get(ob);
		ob_get(self->ob);
		while (*t) t = &(*t)->next;
		q->next = NULL;
		*t = q;
		mutex_unlock(&plock);
		wake_helper();
		return st;
	}
	mutex_unlock(&plock);
	if (st < 0) { io->Status = st; io_info(io, 0); return st; }
	return complete(&r, st, info, false);
}

NTSTATUS pipe_rw(struct object *ob, bool write, HANDLE event, void *apcctx, void *apc, IO_STATUS_BLOCK *io, void *buf, uint32_t len)
{
	return submit(ob, write, event, apc, apcctx, io, buf, len);
}

bool pipe_cancel(struct object *ob, IO_STATUS_BLOCK *io)
{
	bool any = false;
	mutex_lock(&plock);
	for (struct request *r = requests; r; r = r->next) if (r->ob == ob && (!io || r->io == io)) r->cancel = any = true;
	mutex_unlock(&plock);
	if (any) wake_helper();
	return any;
}

static struct object *end_new(struct pipe_name *n, bool server, uint32_t access, uint32_t options)
{
	struct object *ob = ob_new(OB_FILE);
	struct pipe_end *e = calloc(1, sizeof *e);
	ob->file.fd = -1;
	ob->file.kind = 0x11;
	ob->file.access = access;
	ob->file.options = options;
	ob->file.sync = options & 0x30;
	ob->file.pipe = e;
	*e = (struct pipe_end){ .ob = ob, .name = n, .server = server, .message = n->type & 1, .state = server ? 2 : 3 };
	return ob;
}

static MSABI NTSTATUS NtCreateNamedPipeFile(HANDLE *out, uint32_t access, OBJECT_ATTRIBUTES *oa, IO_STATUS_BLOCK *io, uint32_t share, uint32_t disp,
	uint32_t options, uint32_t type, uint32_t readmode, uint32_t completion, uint32_t max, uint32_t inq, uint32_t outq, LARGE_INTEGER *timeout)
{
	char path[4096];
	NTSTATUS st = nt_to_unix(oa, path, sizeof path, true);
	(void)share; (void)readmode; (void)inq; (void)outq; (void)timeout;
	if (st) return st;
	if (strncmp(path, "pipe:", 5)) return STATUS_OBJECT_NAME_INVALID;
	mutex_lock(&plock);
	struct pipe_name *n = find_name(path + 5);
	if (!n) {
		if (disp == 1) { mutex_unlock(&plock); return STATUS_OBJECT_NAME_NOT_FOUND; }
		n = calloc(1, sizeof *n);
		*n = (struct pipe_name){ names, strdup(path + 5), NULL, max, 0, type };
		names = n;
		io_info(io, 2);
	} else {
		if (disp == 2) st = STATUS_ACCESS_DENIED;
		else if (n->count >= n->max) st = STATUS_INSTANCE_NOT_AVAILABLE;
		io_info(io, 1);
	}
	if (!st) {
		struct object *ob = end_new(n, true, access & 0x80000000 ? access | 0x120089 : access, options);
		ob->file.pipe->nonblock = completion;
		ob->file.pipe->next = n->ends;
		n->ends = ob->file.pipe;
		n->count++;
		*out = handle_new(ob, access, oa->Attributes);
	}
	mutex_unlock(&plock);
	return io->Status = st;
}

NTSTATUS pipe_open(const char *name, uint32_t access, uint32_t options, struct object **out)
{
	NTSTATUS st = STATUS_OBJECT_NAME_NOT_FOUND;
	int sv[2];
	mutex_lock(&plock);
	struct pipe_name *n = find_name(name);
	if (n) {
		struct pipe_end *s = n->ends;
		while (s && s->state != 2) s = s->next;
		if (!s) st = STATUS_PIPE_NOT_AVAILABLE;
		else if (socketpair(AF_UNIX, (n->type & 1 ? SOCK_SEQPACKET : SOCK_STREAM) | SOCK_CLOEXEC, 0, sv)) st = errno_status(errno);
		else {
			*out = end_new(n, false, access, options);
			(*out)->file.fd = sv[0];
			s->ob->file.fd = sv[1];
			s->state = 3;
			s->peer = (*out)->file.pipe;
			(*out)->file.pipe->peer = s;
			st = STATUS_SUCCESS;
		}
	}
	mutex_unlock(&plock);
	if (!st) wake_helper();
	return st;
}

void pipe_close(struct file *f)
{
	struct pipe_end *e = f->pipe;
	mutex_lock(&plock);
	if (e->peer) { e->peer->peer = NULL; if (e->peer->state == 3) e->peer->state = 4; }
	if (e->server) {
		struct pipe_end **p = &e->name->ends;
		while (*p && *p != e) p = &(*p)->next;
		if (*p) *p = e->next;
		if (!--e->name->count) {
			struct pipe_name **q = &names;
			while (*q != e->name) q = &(*q)->next;
			*q = e->name->next;
			free(e->name->name);
			free(e->name);
		}
	}
	mutex_unlock(&plock);
	free(e);
	f->pipe = NULL;
}

NTSTATUS pipe_control(struct object *ob, uint32_t code, HANDLE event, void *apcctx, IO_STATUS_BLOCK *io, void *in, uint32_t inlen, void *out, uint32_t outlen)
{
	struct pipe_end *e = ob->file.pipe;
	NTSTATUS st = STATUS_SUCCESS;
	io_info(io, 0);
	switch (code) {
	case 0x110008:                                          /* listen */
		if (!e || !e->server) return STATUS_INVALID_PARAMETER;
		if (e->state == 3) st = STATUS_PIPE_CONNECTED;
		else if (e->state == 4) st = STATUS_PIPE_CLOSING;
		else { e->state = 2; return submit(ob, 2, event, NULL, apcctx, io, NULL, 0); }
		break;
	case 0x110004:                                          /* disconnect */
		if (!e || !e->server) return STATUS_INVALID_PARAMETER;
		mutex_lock(&plock);
		if (e->peer) { e->peer->peer = NULL; e->peer->state = 1; e->peer = NULL; }
		if (ob->file.fd >= 0) { shutdown(ob->file.fd, SHUT_RDWR); close(ob->file.fd); ob->file.fd = -1; }
		e->state = 1;
		mutex_unlock(&plock);
		break;
	case 0x11400c: {                                        /* peek */
		int n = 0;
		uint32_t *d = out;
		if (outlen < 16) return STATUS_INFO_LENGTH_MISMATCH;
		if (ioctl(ob->file.fd, FIONREAD, &n) < 0) return STATUS_PIPE_BROKEN;
		d[0] = e ? e->state : 3; d[1] = n; d[2] = 0; d[3] = 0;
		ssize_t got = 0;
		if (outlen > 16 && n && e) got = recv(ob->file.fd, d + 4, outlen - 16, MSG_PEEK | MSG_DONTWAIT);
		if (!n) {
			struct pollfd p = { ob->file.fd, POLLIN, 0 };
			if (poll(&p, 1, 0) > 0 && (p.revents & POLLHUP)) return STATUS_PIPE_BROKEN;
		}
		io_info(io, 16 + (got > 0 ? got : 0));
		if (n > (int)outlen - 16 && outlen > 16) st = STATUS_BUFFER_OVERFLOW;
		break;
	}
	case 0x110018: st = STATUS_SUCCESS; break;              /* wait for a free instance: opening tells */
	default: st = STATUS_INVALID_DEVICE_REQUEST; trace("pipe control %x", code);
	}
	(void)in; (void)inlen;
	io->Status = st;
	return st;
}

NTSTATUS pipe_query(struct file *f, int cls, void *buf, uint32_t len, IO_STATUS_BLOCK *io)
{
	uint32_t *d = buf;
	int n = 0;
	struct pipe_end *e = f->pipe;
	if (f->kind != 0x11) return STATUS_INVALID_PARAMETER;
	if (cls == 23) {
		if (len < 8) return STATUS_INFO_LENGTH_MISMATCH;
		d[0] = d[1] = 0;
		io_info(io, 8);
		return STATUS_SUCCESS;
	}
	if (len < 40) return STATUS_INFO_LENGTH_MISMATCH;
	if (f->fd >= 0) ioctl(f->fd, FIONREAD, &n);
	d[0] = e ? e->message : 0; d[1] = 2; d[2] = e ? e->name->max : 1; d[3] = e ? e->name->count : 1;
	d[4] = 65536; d[5] = n; d[6] = 65536; d[7] = 65536; d[8] = e ? e->state : 3; d[9] = e ? e->server : 0;
	io_info(io, 40);
	return STATUS_SUCCESS;
}

const struct call pipe_calls[] = { { 0x08f, "NtCreateNamedPipeFile", NtCreateNamedPipeFile }, { 0, NULL, NULL } };
