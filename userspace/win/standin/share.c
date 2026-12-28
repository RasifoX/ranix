/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * share.c: objects that more than one process uses. A child gets the handles
 * marked for inheritance under the same numbers when it starts, and later the
 * ones its parent duplicates into it, over a socket pair.
 *
 * An event, mutant or semaphore begins as plain memory of its process. Before
 * it goes to another one it moves to an eventfd, which can be read when the
 * object is signalled and whose read takes the signal, and a page both map.
 * Not done: names seen by other processes, timers and completion ports of
 * others, handles duplicated by a child into its parent.
 */
#include "standin.h"
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#ifndef STATUS_INSUFFICIENT_RESOURCES
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xC000009A)
#endif
#define STATUS_PROCESS_IS_TERMINATING ((NTSTATUS)0xC000010A)

struct page { int32_t manual, count, max, owner, abandoned; };          /* owner: the process that has the mutant */
struct shared { int ev, mem; struct page *p; };

static bool readable(int fd) { struct pollfd p = { fd, POLLIN, 0 }; return poll(&p, 1, 0) > 0; }
static bool grab(int ev) { uint64_t v; return read(ev, &v, 8) == 8; }
static void give(int ev, uint64_t n) { if (n && write(ev, &n, 8) < 0) trace("shared object: %s", strerror(errno)); }

static struct shared *shared_map(int ev, int mem)
{
	struct shared *s = malloc(sizeof *s);
	struct page *p = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, mem, 0);
	if (!s || p == MAP_FAILED) die("no memory for a shared object");
	*s = (struct shared){ ev, mem, p };
	return s;
}

/* from now on other processes may have it (locked) */
static bool share(struct object *ob)
{
	if (ob->sh) return true;
	bool sem = ob->type == OB_SEMAPHORE, mut = ob->type == OB_MUTANT;
	int mem = memfd_create("object", MFD_CLOEXEC);
	int ev = eventfd(sem ? ob->sema.count : mut ? !ob->mutant.owner : !!ob->signalled, EFD_CLOEXEC | EFD_NONBLOCK | (sem ? EFD_SEMAPHORE : 0));
	if (mem < 0 || ev < 0 || ftruncate(mem, PAGE)) { if (mem >= 0) close(mem); if (ev >= 0) close(ev); return false; }
	ob->sh = shared_map(ev, mem);
	if (sem) { ob->sh->p->count = ob->sema.count; ob->sh->p->max = ob->sema.max; }
	else if (mut) { ob->sh->p->owner = ob->mutant.owner ? getpid() : 0; ob->sh->p->abandoned = ob->mutant.abandoned; }
	else ob->sh->p->manual = ob->event.manual;
	for (struct wblock *b = ob->waiters; b; b = b->next) thread_kick(b->wait->thread);        /* they have to wait for the eventfd now */
	return true;
}

void shared_close(struct object *ob)
{
	munmap(ob->sh->p, PAGE);
	close(ob->sh->ev);
	close(ob->sh->mem);
	free(ob->sh);
}

/* the process that has the mutant ended: a pidfd that can be read, also for a zombie */
static bool owner_gone(struct page *p)
{
	int pid = __atomic_load_n(&p->owner, __ATOMIC_ACQUIRE), fd;
	if (!pid || pid == getpid()) return false;
	fd = syscall(SYS_pidfd_open, pid, 0);
	if (fd < 0) return errno == ESRCH;
	bool gone = readable(fd);
	close(fd);
	return gone;
}

bool shared_ready(struct object *ob, struct thread *t)
{
	if (ob->type == OB_MUTANT) {
		if (ob->mutant.owner) return ob->mutant.owner == t;
		return readable(ob->sh->ev) || owner_gone(ob->sh->p);
	}
	return readable(ob->sh->ev);
}

/* what a satisfied wait takes; false when another process was faster */
bool shared_take(struct object *ob, struct thread *t, bool *abandoned)
{
	struct page *p = ob->sh->p;
	switch (ob->type) {
	case OB_EVENT: return p->manual ? readable(ob->sh->ev) : grab(ob->sh->ev);
	case OB_SEMAPHORE:
		if (!grab(ob->sh->ev)) return false;
		__atomic_sub_fetch(&p->count, 1, __ATOMIC_ACQ_REL);
		return true;
	default:
		if (ob->mutant.owner) { if (ob->mutant.owner != t) return false; ob->mutant.count++; return true; }
		if (grab(ob->sh->ev)) __atomic_store_n(&p->owner, getpid(), __ATOMIC_RELEASE);
		else {
			int pid = __atomic_load_n(&p->owner, __ATOMIC_ACQUIRE);
			if (!owner_gone(p) || !__atomic_compare_exchange_n(&p->owner, &pid, getpid(), false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return false;
			*abandoned = true;
		}
		if (__atomic_exchange_n(&p->abandoned, 0, __ATOMIC_ACQ_REL)) *abandoned = true;
		ob->mutant.owner = t;
		ob->mutant.count = 1;
		return true;
	}
}

void shared_event(struct object *ob, bool on) { if (on) give(ob->sh->ev, 1); else grab(ob->sh->ev); }
bool shared_signalled(struct object *ob) { return readable(ob->sh->ev); }
int shared_count(struct object *ob) { return __atomic_load_n(&ob->sh->p->count, __ATOMIC_ACQUIRE); }

bool shared_release(struct object *ob, int n, int *prev)
{
	struct page *p = ob->sh->p;
	int c = __atomic_load_n(&p->count, __ATOMIC_ACQUIRE);
	do if (n > p->max - c) return false; while (!__atomic_compare_exchange_n(&p->count, &c, c + n, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
	if (prev) *prev = c;
	give(ob->sh->ev, n);
	return true;
}

/* the last release; the caller has cleared the owner in ob */
void shared_free(struct object *ob, bool abandoned)
{
	if (abandoned) ob->sh->p->abandoned = 1;
	__atomic_store_n(&ob->sh->p->owner, 0, __ATOMIC_RELEASE);
	give(ob->sh->ev, 1);
}

/* a wait for all found that not all could be had; abandoned: what shared_take said */
void shared_untake(struct object *ob, bool abandoned)
{
	if (ob->type == OB_EVENT) { if (!ob->sh->p->manual) give(ob->sh->ev, 1); }
	else if (ob->type == OB_SEMAPHORE) shared_release(ob, 1, NULL);
	else if (!--ob->mutant.count) { ob->mutant.owner = NULL; shared_free(ob, abandoned); }
}

/* what a thread that waits has to poll; own: 1 when fd[1] is to be closed after it */
int shared_poll(struct object *ob, int fd[2])
{
	int n = 0, pid = ob->type == OB_MUTANT ? __atomic_load_n(&ob->sh->p->owner, __ATOMIC_ACQUIRE) : 0;
	fd[n++] = ob->sh->ev;
	if (pid && pid != getpid() && (fd[n] = syscall(SYS_pidfd_open, pid, 0)) >= 0) n++;
	return n;
}

/* ---- to another process --------------------------------------------------------- */

struct parcel {
	uint64_t handle;
	int32_t type, nfd, fd[2];
	uint32_t access, attrs;
	union {
		struct { uint64_t size, filesize; uint32_t attrs, prot; } section;
		struct { uint32_t access, share, options, attrs; uint8_t append, sync; } file;
		int32_t pid;
	};
};

/* (locked) the fds in it stay those of the object */
static bool pack(struct object *ob, struct parcel *x)
{
	x->type = ob->type;
	x->nfd = 0;
	switch (ob->type) {
	case OB_EVENT: case OB_MUTANT: case OB_SEMAPHORE:
		if (!share(ob)) return false;
		x->fd[x->nfd++] = ob->sh->ev;
		x->fd[x->nfd++] = ob->sh->mem;
		return true;
	case OB_SECTION:
		if (ob->section.image || ob->section.fd < 0) return false;
		x->fd[x->nfd++] = ob->section.fd;
		x->section.size = ob->section.size; x->section.filesize = ob->section.filesize;
		x->section.attrs = ob->section.attrs; x->section.prot = ob->section.prot;
		return true;
	case OB_FILE: {
		struct file *f = &ob->file;
		if (f->fd < 0) return false;
		x->fd[x->nfd++] = f->fd;
		x->file.access = f->access; x->file.share = f->share; x->file.options = f->options; x->file.attrs = f->attrs;
		x->file.append = f->append; x->file.sync = f->sync || f->pipe;
		return true;
	}
	case OB_PROCESS: x->pid = ob->process.pid; return true;
	default: return false;
	}
}

/* takes the fds */
static struct object *unpack(struct parcel *x)
{
	struct object *ob;
	for (int i = 0; i < x->nfd; i++) fcntl(x->fd[i], F_SETFD, FD_CLOEXEC);
	if (x->type == OB_FILE) {
		ob = file_object(x->fd[0], x->file.access);
		ob->file.share = x->file.share; ob->file.options = x->file.options; ob->file.attrs = x->file.attrs;
		if (ob->file.seekable) ob->file.append = x->file.append;
		ob->file.sync = x->file.sync;
		return ob;
	}
	ob = ob_new(x->type);
	switch (x->type) {
	case OB_EVENT: case OB_MUTANT: case OB_SEMAPHORE:
		ob->sh = shared_map(x->fd[0], x->fd[1]);
		if (x->type == OB_EVENT) ob->event.manual = ob->sh->p->manual;
		if (x->type == OB_SEMAPHORE) ob->sema.max = ob->sh->p->max;
		break;
	case OB_SECTION:
		ob->section.fd = x->fd[0]; ob->section.owns_fd = true;
		ob->section.size = x->section.size; ob->section.filesize = x->section.filesize;
		ob->section.attrs = x->section.attrs; ob->section.prot = x->section.prot;
		break;
	case OB_PROCESS:
		ob->process.pid = x->pid;
		ob->process.pidfd = syscall(SYS_pidfd_open, x->pid, 0);
		ob->process.exit = 0x103;
		break;
	}
	return ob;
}

/* ---- children --------------------------------------------------------------------- */

/* every process started from here: how it ended is kept, as Linux tells it only once */
static struct child { struct child *next; int pid, chan; uint32_t handles; bool exited; NTSTATUS exit; } *children;
static pthread_mutex_t childlock = PTHREAD_MUTEX_INITIALIZER;

static void look(struct child *c)
{
	siginfo_t si;
	memset(&si, 0, sizeof si);
	if (c->exited || waitid(P_PID, c->pid, &si, WEXITED | WNOHANG) || !si.si_pid) return;
	c->exit = si.si_code == CLD_EXITED ? si.si_status : (NTSTATUS)0xC0000005;
	c->exited = true;
	if (c->chan >= 0) close(c->chan);
	c->chan = -1;
}

/* did this child end, and how? */
bool child_ended(int pid, NTSTATUS *code)
{
	bool r = false;
	mutex_lock(&childlock);
	for (struct child *c = children; c; c = c->next) if (c->pid == pid) { look(c); r = c->exited; *code = c->exit; break; }
	mutex_unlock(&childlock);
	return r;
}

/* before a new one starts: what goes with it. mem gets the parcels; the fds stay open in the child */
struct inherit { struct object **obs; int *fds, n, nfds, chan[2]; uint32_t sent; };             /* sent: numbers from SENT_HANDLES on that it has already */

struct inherit *inherit_begin(bool handles, posix_spawn_file_actions_t *fa, int mem)
{
	struct inherit *in = calloc(1, sizeof *in);
	struct { int32_t chan, n; } h = { -1, 0 };
	if (!in) return NULL;
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, in->chan)) { free(in); return NULL; }
	if (in->chan[1] < 3) { int f = fcntl(in->chan[1], F_DUPFD_CLOEXEC, 3); close(in->chan[1]); in->chan[1] = f; }
	posix_spawn_file_actions_adddup2(fa, in->chan[1], in->chan[1]);
	h.chan = in->chan[1];
	off_t at = lseek(mem, 0, SEEK_CUR);
	if (write(mem, &h, sizeof h) < 0) trace("inherit: %s", strerror(errno));
	if (handles) {
		uint32_t access, attrs;
		struct object *ob;
		lock();
		int max = handle_count();
		in->obs = calloc(max + 1, sizeof *in->obs);
		in->fds = calloc(2 * max + 1, sizeof *in->fds);
		for (int i = 0; i < max && in->obs && in->fds; i++) {
			struct parcel x = { 0 };
			if (!(ob = handle_nth(i, &x.handle, &access, &attrs)) || !(attrs & OBJ_INHERIT) || !pack(ob, &x)) continue;
			x.access = access; x.attrs = attrs;
			if (x.handle >= SENT_HANDLES && (x.handle - SENT_HANDLES) / 4 >= in->sent) in->sent = (x.handle - SENT_HANDLES) / 4 + 1;
			for (int k = 0; k < x.nfd; k++) {
				/* 0 to 2 become the standard handles of the child */
				if (x.fd[k] < 3) in->fds[in->nfds++] = x.fd[k] = fcntl(x.fd[k], F_DUPFD_CLOEXEC, 3);
				posix_spawn_file_actions_adddup2(fa, x.fd[k], x.fd[k]);
			}
			ob_get(ob);
			in->obs[in->n++] = ob;
			if (write(mem, &x, sizeof x) != sizeof x) break;
			h.n++;
		}
		unlock();
	}
	if (pwrite(mem, &h, sizeof h, at) < 0) trace("inherit: %s", strerror(errno));
	return in;
}

void inherit_end(struct inherit *in, int pid)
{
	for (int i = 0; i < in->n; i++) ob_put(in->obs[i]);
	for (int i = 0; i < in->nfds; i++) close(in->fds[i]);
	close(in->chan[1]);
	mutex_lock(&childlock);
	for (struct child *c = children; c; c = c->next) look(c);
	struct child *c = pid > 0 ? calloc(1, sizeof *c) : NULL;
	if (c) {
		/* a number that is used again belongs to the new one */
		for (struct child **p = &children; *p; ) if ((*p)->pid == pid) { struct child *old = *p; *p = old->next; free(old); } else p = &(*p)->next;
		*c = (struct child){ .next = children, .pid = pid, .chan = in->chan[0], .handles = in->sent };
		children = c;
	} else close(in->chan[0]);
	mutex_unlock(&childlock);
	free(in->obs);
	free(in->fds);
	free(in);
}

/* in the child, before there is any handle: mem stands behind the parameters */
static int fromparent = -1;
void inherit_receive(int mem, off_t at)
{
	struct { int32_t chan, n; } h;
	struct parcel x;
	if (pread(mem, &h, sizeof h, at) != sizeof h) return;
	at += sizeof h;
	fromparent = h.chan;
	fcntl(fromparent, F_SETFD, FD_CLOEXEC);
	for (int i = 0; i < h.n && pread(mem, &x, sizeof x, at) == sizeof x; i++, at += sizeof x) handle_at((HANDLE)(uintptr_t)x.handle, unpack(&x), x.access, x.attrs);
}

/* a handle in a child; its number is chosen here, and the child finds it when it is used */
NTSTATUS handle_send(int pid, struct object *ob, uint32_t access, uint32_t attrs, HANDLE *out)
{
	union { struct cmsghdr c; char b[CMSG_SPACE(2 * sizeof(int))]; } u;
	struct parcel x = { .access = access, .attrs = attrs };
	NTSTATUS st = STATUS_NOT_SUPPORTED;
	lock();
	bool ok = pack(ob, &x);
	unlock();
	if (!ok) return st;
	mutex_lock(&childlock);
	for (struct child *c = children; c; c = c->next) {
		if (c->pid != pid) continue;
		look(c);
		if (c->exited) { st = STATUS_PROCESS_IS_TERMINATING; break; }
		x.handle = SENT_HANDLES + 4ull * c->handles;
		struct iovec io = { &x, sizeof x };
		struct msghdr m = { .msg_iov = &io, .msg_iovlen = 1 };
		if (x.nfd) {
			m.msg_control = u.b;
			m.msg_controllen = CMSG_SPACE(x.nfd * sizeof(int));
			memset(&u, 0, sizeof u);
			u.c = (struct cmsghdr){ .cmsg_len = CMSG_LEN(x.nfd * sizeof(int)), .cmsg_level = SOL_SOCKET, .cmsg_type = SCM_RIGHTS };
			memcpy(CMSG_DATA(&u.c), x.fd, x.nfd * sizeof(int));
		}
		/* a child that never looks at them fills the socket: do not wait for it */
		if (sendmsg(c->chan, &m, MSG_NOSIGNAL | MSG_DONTWAIT) < 0) { st = errno == EAGAIN || errno == ETOOMANYREFS ? STATUS_INSUFFICIENT_RESOURCES : errno_status(errno); break; }
		c->handles++;
		if (out) *out = (HANDLE)(uintptr_t)x.handle;
		st = STATUS_SUCCESS;
		break;
	}
	mutex_unlock(&childlock);
	return st;
}

/* (locked) the next handle the parent sent, if there is one */
bool handle_receive(uint32_t *index, struct object **ob, uint32_t *access, uint32_t *attrs)
{
	union { struct cmsghdr c; char b[CMSG_SPACE(2 * sizeof(int))]; } u;
	struct parcel x;
	struct iovec io = { &x, sizeof x };
	struct msghdr m = { .msg_iov = &io, .msg_iovlen = 1, .msg_control = u.b, .msg_controllen = sizeof u.b };
	if (fromparent < 0 || recvmsg(fromparent, &m, MSG_DONTWAIT | MSG_CMSG_CLOEXEC) != sizeof x) return false;
	struct cmsghdr *c = CMSG_FIRSTHDR(&m);
	if (x.nfd) { if (!c || c->cmsg_len != CMSG_LEN(x.nfd * sizeof(int))) return false; memcpy(x.fd, CMSG_DATA(c), x.nfd * sizeof(int)); }
	*index = (x.handle - SENT_HANDLES) / 4;
	*access = x.access;
	*attrs = x.attrs;
	*ob = unpack(&x);
	return true;
}
