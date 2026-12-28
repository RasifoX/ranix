/* SPDX-License-Identifier: EUPL-1.2 */
/* core.c: handles, objects, waits and completion ports of the stand-in */
#include "standin.h"
#include <linux/futex.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/syscall.h>
#include "rxsock.h"

__thread struct thread *self;
struct thread *threads;
int g_trace;

static pthread_mutex_t biglock = PTHREAD_MUTEX_INITIALIZER;

struct slot { struct object *ob; uint32_t access, attrs; int nextfree; };
static struct slot *slots;
static int nslots, freeslot = -1;
static struct slot *sent;               /* handles the parent put here, from SENT_HANDLES on */
static uint32_t nsent;
static struct object *names;            /* named objects of this process */

/* a thread with a lock of ours is not stopped: thread.c */
void mutex_lock(pthread_mutex_t *m) { if (self) self->held++; pthread_mutex_lock(m); }
void mutex_unlock(pthread_mutex_t *m) { pthread_mutex_unlock(m); if (self) self->held--; }
void lock(void) { mutex_lock(&biglock); }
void unlock(void) { mutex_unlock(&biglock); }

void die(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "winstart: ");
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
	_exit(127);
}

void trace(const char *fmt, ...)
{
	char b[1024];
	va_list ap;
	if (!g_trace) return;
	va_start(ap, fmt);
	int n = snprintf(b, sizeof b, "[%d nt] ", self ? self->tid : 0);
	n += vsnprintf(b + n, sizeof b - n - 1, fmt, ap);
	va_end(ap);
	if (n > (int)sizeof b - 2) n = sizeof b - 2;
	b[n++] = '\n';
	if (write(2, b, n) < 0) return;
}

void futex_wait(int *word, int val, const struct timespec *abs)
{
	syscall(SYS_futex, word, FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG, val, abs, NULL, FUTEX_BITSET_MATCH_ANY);
}

void futex_wake(int *word, int n)
{
	syscall(SYS_futex, word, FUTEX_WAKE | FUTEX_PRIVATE_FLAG, n, NULL, NULL, 0);
}

int64_t now_mono(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 10000000ll + t.tv_nsec / 100;
}

int64_t now_real(void)
{
	struct timespec t;
	clock_gettime(CLOCK_REALTIME, &t);
	return t.tv_sec * 10000000ll + t.tv_nsec / 100 + TICKS_1970;
}

NTSTATUS errno_status(int e)
{
	switch (e) {
	case 0: return STATUS_SUCCESS;
	case EPERM: case EACCES: return STATUS_ACCESS_DENIED;
	case ENOENT: return STATUS_OBJECT_NAME_NOT_FOUND;
	case EEXIST: return STATUS_OBJECT_NAME_COLLISION;
	case ENOTDIR: return STATUS_OBJECT_PATH_NOT_FOUND;
	case EISDIR: return STATUS_FILE_IS_A_DIRECTORY;
	case ENOTEMPTY: return STATUS_DIRECTORY_NOT_EMPTY;
	case ENOSPC: case EDQUOT: return STATUS_DISK_FULL;
	case EROFS: return STATUS_MEDIA_WRITE_PROTECTED;
	case EMFILE: case ENFILE: return STATUS_TOO_MANY_OPENED_FILES;
	case ENOMEM: return STATUS_NO_MEMORY;
	case EXDEV: return STATUS_NOT_SAME_DEVICE;
	case ENAMETOOLONG: return STATUS_NAME_TOO_LONG;
	case EINVAL: return STATUS_INVALID_PARAMETER;
	case EPIPE: return STATUS_PIPE_CLOSING;
	case EBADF: return STATUS_INVALID_HANDLE;
	case EFAULT: return STATUS_ACCESS_VIOLATION;
	case EIO: return STATUS_IO_DEVICE_ERROR;
	case ESPIPE: return STATUS_INVALID_DEVICE_REQUEST;
	default: return STATUS_UNSUCCESSFUL;
	}
}

size_t utf16_utf8(const WCHAR *s, size_t n, char *out, size_t max)
{
	size_t o = 0;
	for (size_t i = 0; i < n; i++) {
		uint32_t c = s[i];
		if (c >= 0xd800 && c < 0xdc00 && i + 1 < n && s[i + 1] >= 0xdc00 && s[i + 1] < 0xe000)
			c = 0x10000 + ((c - 0xd800) << 10) + (s[++i] - 0xdc00);
		int l = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
		if (o + l >= max) break;
		if (l == 1) out[o] = c;
		else {
			for (int k = l - 1; k > 0; k--) { out[o + k] = 0x80 | (c & 63); c >>= 6; }
			out[o] = (0xf00 >> l) | c;
		}
		o += l;
	}
	out[o] = 0;
	return o;
}

size_t utf8_utf16(const char *in, size_t n, WCHAR *out, size_t max)
{
	const unsigned char *s = (const void *)in;
	size_t o = 0;
	for (size_t i = 0; i < n && o + 2 < max; ) {
		uint32_t c = s[i++];
		int more = c < 0x80 ? 0 : c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
		if (more) c &= 0x3f >> more;
		while (more-- && i < n && (s[i] & 0xc0) == 0x80) c = c << 6 | (s[i++] & 0x3f);
		if (c >= 0x10000) { c -= 0x10000; out[o++] = 0xd800 | c >> 10; c = 0xdc00 | (c & 0x3ff); }
		out[o++] = c;
	}
	out[o] = 0;
	return o;
}

/* ---- objects and handles ------------------------------------------------ */

struct object *ob_new(enum obtype type)
{
	struct object *ob = calloc(1, sizeof *ob);
	if (!ob) die("out of memory");
	ob->type = type;
	ob->refs = 1;
	return ob;
}

void ob_get(struct object *ob) { __atomic_add_fetch(&ob->refs, 1, __ATOMIC_RELAXED); }

void ob_put(struct object *ob)
{
	if (__atomic_sub_fetch(&ob->refs, 1, __ATOMIC_ACQ_REL)) return;
	if (ob->name) {
		lock();
		for (struct object **p = &names; *p; p = &(*p)->nextname)
			if (*p == ob) { *p = ob->nextname; break; }
		unlock();
		free(ob->name);
	}
	switch (ob->type) {
	case OB_FILE: file_close(ob); break;
	case OB_SECTION: if (ob->section.owns_fd) close(ob->section.fd); free(ob->section.path); break;
	case OB_PROCESS: if (ob->process.pidfd > 0) close(ob->process.pidfd); break;
	case OB_FD: close(ob->fd.fd); break;
	case OB_THREAD: free(ob->thread->name); free(ob->thread); break;
	case OB_IOCP:
		for (struct iopacket *p = ob->iocp.head, *n; p; p = n) { n = p->next; free(p); }
		break;
	default: break;
	}
	if (ob->sh) shared_close(ob);
	free(ob);
}

/* (locked) twice as many slots; the new ones come first in the free list */
static void slots_grow(void)
{
	int n = nslots ? nslots * 2 : 256;
	slots = realloc(slots, n * sizeof *slots);
	if (!slots) die("out of memory");
	for (int i = nslots; i < n; i++) slots[i] = (struct slot){ .nextfree = i + 1 < n ? i + 1 : freeslot };
	freeslot = nslots;
	nslots = n;
}

HANDLE handle_new(struct object *ob, uint32_t access, uint32_t attrs)
{
	lock();
	if (freeslot < 0) slots_grow();
	int i = freeslot;
	freeslot = slots[i].nextfree;
	slots[i] = (struct slot){ ob, access, attrs, -1 };
	ob->handles++;
	unlock();
	return (HANDLE)(uintptr_t)((i + 1) * 4);
}

static void sent_grow(uint32_t i)
{
	uint32_t n = (i + 32) & ~31u;
	sent = realloc(sent, n * sizeof *sent);
	if (!sent) die("out of memory");
	memset(sent + nsent, 0, (n - nsent) * sizeof *sent);
	nsent = n;
}

/* a handle with a number of the parent's */
void handle_at(HANDLE h, struct object *ob, uint32_t access, uint32_t attrs)
{
	uintptr_t i = ((uintptr_t)h >> 2) - 1;
	lock();
	if ((uintptr_t)h >= SENT_HANDLES) {
		i -= SENT_HANDLES / 4 - 1;
		if (i >= nsent) sent_grow(i);
		sent[i] = (struct slot){ ob, access, attrs, -1 };
	} else {
		while (i >= (uintptr_t)nslots) slots_grow();
		for (int *p = &freeslot; *p >= 0; p = &slots[*p].nextfree) if ((uintptr_t)*p == i) { *p = slots[i].nextfree; break; }
		slots[i] = (struct slot){ ob, access, attrs, -1 };
	}
	ob->handles++;
	unlock();
}

int handle_count(void) { return nslots + nsent; }
struct object *handle_nth(int i, uint64_t *h, uint32_t *access, uint32_t *attrs)
{
	struct slot *s = i < nslots ? &slots[i] : &sent[i - nslots];
	*h = i < nslots ? (i + 1) * 4ull : SENT_HANDLES + (i - nslots) * 4ull;
	*access = s->access;
	*attrs = s->attrs;
	return s->ob;
}

/* (locked) handles from the parent are fetched when one is asked for that is not here yet */
static struct slot *slot_sent(uint64_t i)
{
	struct object *ob;
	uint32_t k, access, attrs;
	while ((i >= nsent || !sent[i].ob) && handle_receive(&k, &ob, &access, &attrs)) {
		if (k >= nsent) sent_grow(k);
		sent[k] = (struct slot){ ob, access, attrs, -1 };
		ob->handles++;
	}
	return i < nsent && sent[i].ob ? &sent[i] : NULL;
}

static struct slot *slot_of(HANDLE h)
{
	uintptr_t v = (uintptr_t)h;
	if (v >= SENT_HANDLES && v < 2 * SENT_HANDLES) return slot_sent((v - SENT_HANDLES) >> 2);
	if (!v || (v >> 2) - 1 >= (uintptr_t)nslots) return NULL;
	struct slot *s = &slots[(v >> 2) - 1];
	return s->ob ? s : NULL;
}

uint32_t handle_access(HANDLE h)
{
	lock();
	struct slot *s = slot_of(h);
	uint32_t a = s ? s->access : 0;
	unlock();
	return a;
}

static struct object *selfprocess;

NTSTATUS ob_ref(HANDLE h, enum obtype type, struct object **out)
{
	NTSTATUS st = STATUS_SUCCESS;
	*out = NULL;
	if (h == (HANDLE)-2 && self && (type == OB_THREAD || !type)) { ob_get(self->ob); *out = self->ob; return st; }
	lock();
	if (h == (HANDLE)-1 && (type == OB_PROCESS || !type)) {
		if (!selfprocess) {
			selfprocess = ob_new(OB_PROCESS);
			selfprocess->process.self = true;
			selfprocess->process.pid = getpid();
			selfprocess->process.exit = 0x103;
		}
		*out = selfprocess;
	} else {
		struct slot *s = slot_of(h);
		if (!s) st = STATUS_INVALID_HANDLE;
		else if (type && s->ob->type != type) st = STATUS_OBJECT_TYPE_MISMATCH;
		else *out = s->ob;
	}
	if (*out) ob_get(*out);
	unlock();
	return st;
}

static MSABI NTSTATUS NtClose(HANDLE h)
{
	if (h == (HANDLE)-1 || h == (HANDLE)-2) return STATUS_SUCCESS;
	lock();
	struct slot *s = slot_of(h);
	if (!s) { unlock(); return STATUS_INVALID_HANDLE; }
	struct object *ob = s->ob;
	bool last = !--ob->handles;
	if ((uintptr_t)h >= SENT_HANDLES) s->ob = NULL;
	else {
		*s = (struct slot){ .nextfree = freeslot };
		freeslot = s - slots;
	}
	unlock();
	if (last && ob->type == OB_FILE && ob->file.issock) sock_cancel(ob, NULL);     /* nobody can wait for them any more */
	ob_put(ob);
	return STATUS_SUCCESS;
}

static MSABI NTSTATUS NtDuplicateObject(HANDLE sp, HANDLE h, HANDLE tp, HANDLE *out, uint32_t access, uint32_t attrs, uint32_t options)
{
	struct object *ob;
	struct object *from = NULL, *to = NULL;
	NTSTATUS st = ob_ref(sp, OB_PROCESS, &from);
	if (!st && tp) st = ob_ref(tp, OB_PROCESS, &to);
	if (!st && !from->process.self) st = STATUS_NOT_SUPPORTED;     /* the handles of others are not known here */
	if (!st) st = ob_ref(h, 0, &ob);
	int pid = to && !to->process.self ? to->process.pid : 0;
	if (from) ob_put(from);
	if (to) ob_put(to);
	if (st) return st;
	uint32_t a = options & 2 ? (h == (HANDLE)-1 || h == (HANDLE)-2 ? 0x1fffff : handle_access(h)) : access;
	if (pid) {
		st = handle_send(pid, ob, a, attrs, out);
		ob_put(ob);
		if (options & 1) NtClose(h);
		return st;
	}
	if (out) *out = handle_new(ob, a, attrs);
	else ob_put(ob);
	if (options & 1) NtClose(h);
	return STATUS_SUCCESS;
}

static const char *const typenames[] = { "", "Event", "Mutant", "Semaphore", "Timer", "File", "Section", "Thread", "Process", "IoCompletion", "File", "File" };

static NTSTATUS put_string(void *buf, uint32_t len, uint32_t *ret, const char *s, size_t headsize)
{
	size_t n = strlen(s), need = headsize + (n + 1) * 2;
	if (ret) *ret = need;
	if (len < need) return STATUS_INFO_LENGTH_MISMATCH;
	UNICODE_STRING *u = buf;
	memset(buf, 0, headsize);
	u->Buffer = (WCHAR *)((char *)buf + headsize);
	u->Length = utf8_utf16(s, n, u->Buffer, n + 1 + 2) * 2;
	u->MaximumLength = u->Length + 2;
	return STATUS_SUCCESS;
}

static MSABI NTSTATUS NtQueryObject(HANDLE h, int cls, void *buf, uint32_t len, uint32_t *ret)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, 0, &ob);
	if (st) return st;
	lock();
	struct slot *s = slot_of(h);
	uint32_t attrs = s ? s->attrs : 0, access = s ? s->access : 0x1fffff;
	unlock();
	if (cls == 0) {
		uint32_t *b = buf;
		if (len < 56) st = STATUS_INFO_LENGTH_MISMATCH;
		else { memset(b, 0, 56); b[0] = attrs; b[1] = access; b[2] = 1; b[3] = ob->refs; if (ret) *ret = 56; }
	} else if (cls == 1) {
		char rest[4096], full[4110], d = ob->type == OB_FILE && ob->file.path ? unix_to_dos(ob->file.path, rest, sizeof rest) : 0;
		if (d) snprintf(full, sizeof full, "\\??\\%c:%s", d, rest);
		st = put_string(buf, len, ret, d ? full : ob->type == OB_FILE && ob->file.path ? ob->file.path : ob->name ? ob->name : "", 16);
	} else if (cls == 2) {
		st = put_string(buf, len, ret, typenames[ob->type], 0x68);
	} else if (cls == 4) {
		uint8_t *b = buf;
		if (len < 2) st = STATUS_INFO_LENGTH_MISMATCH;
		else { b[0] = !!(attrs & OBJ_INHERIT); b[1] = !!(attrs & 1); if (ret) *ret = 2; }
	} else st = STATUS_INVALID_INFO_CLASS;
	ob_put(ob);
	return st;
}

static MSABI NTSTATUS NtSetInformationObject(HANDLE h, int cls, void *buf, uint32_t len)
{
	uint8_t *b = buf;
	if (cls != 4 || len < 2) return STATUS_INVALID_INFO_CLASS;
	lock();
	struct slot *s = slot_of(h);
	if (s) s->attrs = (b[0] ? OBJ_INHERIT : 0) | (b[1] ? 1 : 0);
	unlock();
	return s ? STATUS_SUCCESS : STATUS_INVALID_HANDLE;
}

char *name_utf8(const OBJECT_ATTRIBUTES *oa)
{
	if (!oa || !oa->ObjectName || !oa->ObjectName->Length) return NULL;
	size_t n = oa->ObjectName->Length / 2, max = n * 3 + 1;
	char *s = malloc(max);
	utf16_utf8(oa->ObjectName->Buffer, n, s, max);
	return s;
}

/* Create or open by name. *ob comes in as a new object, goes out as the one to use. */
static NTSTATUS named(struct object **ob, const OBJECT_ATTRIBUTES *oa, uint32_t access, HANDLE *out)
{
	char *name = name_utf8(oa);
	uint32_t attrs = oa ? oa->Attributes : 0;
	NTSTATUS st = STATUS_SUCCESS;
	if (name) {
		struct object *o;
		lock();
		for (o = names; o && strcmp(o->name, name); o = o->nextname) ;
		if (o) {
			if (o->type != (*ob)->type) st = STATUS_OBJECT_TYPE_MISMATCH;
			else if (!(attrs & OBJ_OPENIF)) st = STATUS_OBJECT_NAME_COLLISION;
			else { ob_get(o); st = STATUS_OBJECT_NAME_EXISTS; }
			free(name);
		} else { (*ob)->name = name; (*ob)->nextname = names; names = *ob; }
		unlock();
		if (o) {
			ob_put(*ob);
			if (st < 0) return st;
			*ob = o;
		}
	}
	*out = handle_new(*ob, access, attrs);
	return st;
}

static NTSTATUS open_named(HANDLE *out, uint32_t access, const OBJECT_ATTRIBUTES *oa, enum obtype type)
{
	char *name = name_utf8(oa);
	struct object *o;
	if (!name) return STATUS_OBJECT_NAME_INVALID;
	lock();
	for (o = names; o && strcmp(o->name, name); o = o->nextname) ;
	if (o && o->type == type) ob_get(o);
	unlock();
	free(name);
	if (!o) return STATUS_OBJECT_NAME_NOT_FOUND;
	if (o->type != type) return STATUS_OBJECT_TYPE_MISMATCH;
	*out = handle_new(o, access, oa->Attributes);
	return STATUS_SUCCESS;
}

NTSTATUS section_named(struct object **ob, const OBJECT_ATTRIBUTES *oa, uint32_t access, HANDLE *out) { return named(ob, oa, access, out); }
NTSTATUS section_open(HANDLE *out, uint32_t access, const OBJECT_ATTRIBUTES *oa) { return open_named(out, access, oa, OB_SECTION); }

#define STATUS_INVALID_PARAMETER_MIX ((NTSTATUS)0xC0000030)

/* ---- waits ---------------------------------------------------------------- */

static bool fd_ready(int fd, uint32_t flags)
{
	struct pollfd p = { fd, (flags & RTX_FD_WAIT_READ ? POLLIN : 0) | (flags & RTX_FD_WAIT_WRITE ? POLLOUT : 0), 0 };
	return poll(&p, 1, 0) > 0;
}

static bool is_signalled(struct object *ob, struct thread *t)
{
	if (ob->sh) return shared_ready(ob, t);
	switch (ob->type) {
	case OB_MUTANT: return !ob->mutant.owner || ob->mutant.owner == t;
	case OB_SEMAPHORE: return ob->sema.count > 0;
	case OB_TIMER: return ob->signalled || (ob->timer.due && ob->timer.due <= now_mono());
	case OB_FD: return fd_ready(ob->fd.fd, ob->fd.flags);
	case OB_PROCESS: return !ob->process.self && (ob->process.exited || fd_ready(ob->process.pidfd, RTX_FD_WAIT_READ));
	case OB_IOCP: return ob->iocp.count > ob->iocp.kept;
	default: return ob->signalled;
	}
}

/* take what a satisfied wait takes; true when the mutant had been abandoned */
static bool consume(struct object *ob, struct thread *t)
{
	switch (ob->type) {
	case OB_EVENT: if (!ob->event.manual) ob->signalled = 0; break;
	case OB_SEMAPHORE: ob->sema.count--; break;
	case OB_MUTANT: {
		bool a = ob->mutant.abandoned;
		ob->mutant.owner = t; ob->mutant.count++; ob->mutant.abandoned = false;
		return a;
	}
	case OB_TIMER: {
		int64_t now = now_mono();
		if (ob->timer.due && ob->timer.due <= now) {
			if (ob->timer.period) while (ob->timer.due <= now) ob->timer.due += ob->timer.period;
			else ob->timer.due = 0;
			ob->signalled = 1;
		}
		if (!ob->timer.manual) ob->signalled = 0;
		break;
	}
	default: break;
	}
	return false;
}

/* can this wait end now? then end it (locked) */
static bool try_satisfy(struct wait *w)
{
	if (w->done) return true;
	if (w->all) {
		bool ab = false, was[MAXWAIT] = { false };
		for (int i = 0; i < w->n; i++) if (!is_signalled(w->blocks[i].ob, w->thread)) return false;
		/* first those that another process may take away meanwhile */
		for (int i = 0; i < w->n; i++) {
			if (!w->blocks[i].ob->sh || shared_take(w->blocks[i].ob, w->thread, &was[i])) continue;
			while (i--) if (w->blocks[i].ob->sh) shared_untake(w->blocks[i].ob, was[i]);
			return false;
		}
		for (int i = 0; i < w->n; i++) ab |= was[i];
		for (int i = 0; i < w->n; i++) if (!w->blocks[i].ob->sh) ab |= consume(w->blocks[i].ob, w->thread);
		w->result = ab ? STATUS_ABANDONED : 0;
		w->done = 1;
		return true;
	}
	for (int i = 0; i < w->n; i++) {
		if (!is_signalled(w->blocks[i].ob, w->thread)) continue;
		bool ab = false;
		if (w->blocks[i].ob->sh) { if (!shared_take(w->blocks[i].ob, w->thread, &ab)) continue; }
		else ab = consume(w->blocks[i].ob, w->thread);
		if (w->take) w->blocks[i].ob->iocp.kept++;
		w->result = i + (ab ? STATUS_ABANDONED : 0);
		w->done = 1;
		return true;
	}
	return false;
}

void thread_kick(struct thread *t)
{
	__atomic_store_n(&t->wake, 1, __ATOMIC_RELEASE);
	if (t->polling) { uint64_t one = 1; if (write(t->eventfd, &one, 8) < 0) return; }
	else futex_wake(&t->wake, 1);
}

void ob_signal(struct object *ob)
{
	for (struct wblock *b = ob->waiters, *n; b; b = n) {
		n = b->next;
		if (ob->type == OB_IOCP && ob->iocp.count <= ob->iocp.kept) break;
		if (b->wait->done) continue;
		/* a wait for all looks again at what it has to poll: another process may have taken one of the others */
		if (try_satisfy(b->wait) || b->wait->all) thread_kick(b->wait->thread);
		if (ob->type == OB_TIMER) thread_kick(b->wait->thread);         /* look at the new due time */
	}
}

static void link_wait(struct wait *w)
{
	for (int i = 0; i < w->n; i++) {
		struct wblock *b = &w->blocks[i], **p = &b->ob->waiters;
		/* a port gives work to the thread that came last, the others first come, first served */
		if (!w->take) while (*p) p = &(*p)->next;
		b->next = *p; b->prev = p; *p = b;
		if (b->next) b->next->prev = &b->next;
	}
}

static void unlink_wait(struct wait *w)
{
	for (int i = 0; i < w->n; i++) {
		struct wblock *b = &w->blocks[i];
		*b->prev = b->next;
		if (b->next) b->next->prev = b->prev;
	}
}

/* due APC timers of this thread become APCs (locked); returns the next due time or 0 */
static int64_t apc_timers(struct thread *t)
{
	int64_t now = now_mono(), next = 0;
	for (struct object *o = t->apctimers; o; o = o->timer.nextapc) {
		if (o->timer.apc && o->timer.due && o->timer.due <= now) {
			struct apc *a = calloc(1, sizeof *a);
			int64_t r = now_real();
			a->routine = o->timer.apc; a->a1 = o->timer.apcarg;
			a->a2 = (void *)(uintptr_t)(uint32_t)r; a->a3 = (void *)(uintptr_t)(r >> 32);
			*t->apctail = a; t->apctail = &a->next;
			o->signalled = 1;
			if (o->timer.period) while (o->timer.due <= now) o->timer.due += o->timer.period;
			else o->timer.due = 0;
		}
		if (o->timer.due && (!next || o->timer.due < next)) next = o->timer.due;
	}
	return next;
}

/* the earliest moment something in this wait changes by itself; 0 = never */
static int64_t next_due(struct wait *w, int64_t deadline, bool alertable)
{
	int64_t d = deadline, a = alertable ? apc_timers(w->thread) : 0;
	if (a && (!d || a < d)) d = a;
	for (int i = 0; i < w->n; i++) {
		struct object *o = w->blocks[i].ob;
		if (o->type == OB_TIMER && o->timer.due && (!d || o->timer.due < d)) d = o->timer.due;
	}
	return d;
}

static void block(struct thread *t, struct wait *w, int64_t until)
{
	struct pollfd p[2 * MAXWAIT + 1];
	int np = 0, tmp[MAXWAIT], nt = 0, fd[2], ready = 0;
	for (int i = 0; i < w->n; i++) {
		struct object *o = w->blocks[i].ob;
		/* of all, only those that are missing: a ready one would end the poll at once, again and again */
		if (w->all && is_signalled(o, t)) { ready++; continue; }
		if (o->type == OB_FD) p[np++] = (struct pollfd){ o->fd.fd, (o->fd.flags & RTX_FD_WAIT_READ ? POLLIN : 0) | (o->fd.flags & RTX_FD_WAIT_WRITE ? POLLOUT : 0), 0 };
		if (o->sh && !(o->type == OB_MUTANT && o->mutant.owner)) {
			int k = shared_poll(o, fd);
			for (int j = 0; j < k; j++) p[np++] = (struct pollfd){ fd[j], POLLIN, 0 };
			if (k > 1) tmp[nt++] = fd[1];
		}
		if (o->type == OB_PROCESS && !o->process.self) p[np++] = (struct pollfd){ o->process.pidfd, POLLIN, 0 };
	}
	if (w->all && ready == w->n) {          /* the last one came meanwhile */
		while (nt) close(tmp[--nt]);
		unlock();
		sched_yield();
		lock();
		return;
	}
	t->polling = np > 0;
	unlock();
	if (np) {
		struct timespec ts, *tp = NULL;
		if (until) { int64_t left = until - now_mono(); if (left < 0) left = 0; ts.tv_sec = left / 10000000; ts.tv_nsec = left % 10000000 * 100; tp = &ts; }
		p[np] = (struct pollfd){ t->eventfd, POLLIN, 0 };
		if (!__atomic_load_n(&t->wake, __ATOMIC_ACQUIRE)) { t->idle = 1; ppoll(p, np + 1, tp, NULL); t->idle = 0; }
		uint64_t v;
		if (p[np].revents && read(t->eventfd, &v, 8) < 0) { /* nothing to clear */ }
		while (nt) close(tmp[--nt]);
	} else {
		struct timespec abs = { until / 10000000, until % 10000000 * 100 };
		if (!__atomic_load_n(&t->wake, __ATOMIC_ACQUIRE)) { t->idle = 1; futex_wait(&t->wake, 0, until ? &abs : NULL); t->idle = 0; }
	}
	lock();
	t->polling = false;
	__atomic_store_n(&t->wake, 0, __ATOMIC_RELAXED);
}

static NTSTATUS wait_for(struct object **obs, int n, bool all, bool take, bool alertable, const LARGE_INTEGER *timeout)
{
	struct thread *t = self;
	struct wait w = { .thread = t, .n = n, .all = all, .take = take };
	int64_t deadline = 0;
	bool forever = !timeout, linked = false;
	for (int i = 0; i < n; i++) { w.blocks[i].ob = obs[i]; w.blocks[i].wait = &w; }
	if (timeout) {
		int64_t q = timeout->QuadPart;
		if (q == INT64_MIN) forever = true;
		else deadline = q <= 0 ? now_mono() - q : now_mono() + (q - now_real());
		if (!forever && deadline <= 0) deadline = 1;
	}
	lock();
	for (;;) {
		if (n && try_satisfy(&w)) break;
		if (alertable) {
			apc_timers(t);
			if (t->apcs) { w.result = STATUS_USER_APC; break; }
			if (t->alerted) { t->alerted = 0; w.result = STATUS_ALERTED; break; }
		}
		if (!forever && now_mono() >= deadline) { w.result = STATUS_TIMEOUT; break; }
		if (!linked) { link_wait(&w); linked = true; }
		t->in_wait = 1 + alertable;
		block(t, &w, next_due(&w, forever ? 0 : deadline, alertable));
		t->in_wait = 0;
	}
	if (linked) unlink_wait(&w);
	unlock();
	suspend_point();
	return w.result;
}

NTSTATUS wait_objects(struct object **obs, int n, bool all, bool alertable, const LARGE_INTEGER *timeout) { return wait_for(obs, n, all, false, alertable, timeout); }

static MSABI NTSTATUS NtWaitForMultipleObjects(uint32_t n, const HANDLE *h, int any, BOOLEAN alertable, const LARGE_INTEGER *timeout)
{
	struct object *obs[MAXWAIT];
	NTSTATUS st = STATUS_SUCCESS;
	uint32_t i;
	if (!n || n > MAXWAIT) return STATUS_INVALID_PARAMETER;
	for (i = 0; i < n; i++) if ((st = ob_ref(h[i], 0, &obs[i]))) break;
	if (!st && !any) for (uint32_t k = 1; k < n; k++) for (uint32_t j = 0; j < k; j++) if (obs[j] == obs[k]) st = STATUS_INVALID_PARAMETER_MIX;
	if (!st) {
		st = wait_objects(obs, n, !any, alertable, timeout);
		if (st == STATUS_USER_APC) st = deliver_apcs();
	}
	while (i--) ob_put(obs[i]);
	return st;
}

static MSABI NTSTATUS NtWaitForSingleObject(HANDLE h, BOOLEAN alertable, const LARGE_INTEGER *timeout)
{
	return NtWaitForMultipleObjects(1, &h, 1, alertable, timeout);
}

static MSABI NTSTATUS NtDelayExecution(BOOLEAN alertable, const LARGE_INTEGER *timeout)
{
	if (timeout && !timeout->QuadPart && !alertable) { sched_yield(); return STATUS_SUCCESS; }
	NTSTATUS st = wait_objects(NULL, 0, false, alertable, timeout);
	if (st == STATUS_USER_APC) st = deliver_apcs();
	return st == STATUS_TIMEOUT ? STATUS_SUCCESS : st;
}

static MSABI NTSTATUS NtYieldExecution(void) { sched_yield(); return STATUS_SUCCESS; }

/* ---- events, mutants, semaphores, timers ------------------------------------ */

static MSABI NTSTATUS NtCreateEvent(HANDLE *out, uint32_t access, OBJECT_ATTRIBUTES *oa, int type, BOOLEAN state)
{
	struct object *ob = ob_new(OB_EVENT);
	ob->event.manual = type == 0;
	ob->signalled = !!state;
	return named(&ob, oa, access, out);
}

static MSABI NTSTATUS NtOpenEvent(HANDLE *out, uint32_t access, OBJECT_ATTRIBUTES *oa) { return open_named(out, access, oa, OB_EVENT); }

void event_set(struct object *ob) { if (ob->sh) shared_event(ob, true); else ob->signalled = 1; ob_signal(ob); }

static NTSTATUS event_op(HANDLE h, int op, int *prev)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, OB_EVENT, &ob);
	if (st) return st;
	lock();
	if (prev) *prev = ob->sh ? shared_signalled(ob) : ob->signalled;
	if (op) event_set(ob);
	if (op != 1) { if (ob->sh) shared_event(ob, false); else ob->signalled = 0; }
	unlock();
	ob_put(ob);
	return st;
}

static MSABI NTSTATUS NtSetEvent(HANDLE h, int *prev) { return event_op(h, 1, prev); }
static MSABI NTSTATUS NtResetEvent(HANDLE h, int *prev) { return event_op(h, 0, prev); }
static MSABI NTSTATUS NtClearEvent(HANDLE h) { return event_op(h, 0, NULL); }
static MSABI NTSTATUS NtPulseEvent(HANDLE h, int *prev) { return event_op(h, 2, prev); }

static MSABI NTSTATUS NtQueryEvent(HANDLE h, int cls, void *buf, uint32_t len, uint32_t *ret)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, OB_EVENT, &ob);
	if (st) return st;
	if (len < 8) st = STATUS_INFO_LENGTH_MISMATCH;
	else { int *b = buf; b[0] = !ob->event.manual; b[1] = ob->sh ? shared_signalled(ob) : ob->signalled; if (ret) *ret = 8; }
	ob_put(ob);
	(void)cls;
	return st;
}

static MSABI NTSTATUS NtCreateMutant(HANDLE *out, uint32_t access, OBJECT_ATTRIBUTES *oa, BOOLEAN own)
{
	struct object *ob = ob_new(OB_MUTANT);
	if (own) { ob->mutant.owner = self; ob->mutant.count = 1; }
	return named(&ob, oa, access, out);
}

static MSABI NTSTATUS NtOpenMutant(HANDLE *out, uint32_t access, OBJECT_ATTRIBUTES *oa) { return open_named(out, access, oa, OB_MUTANT); }

static MSABI NTSTATUS NtReleaseMutant(HANDLE h, int *prev)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, OB_MUTANT, &ob);
	if (st) return st;
	lock();
	if (ob->mutant.owner != self) st = STATUS_MUTANT_NOT_OWNED;
	else {
		if (prev) *prev = 1 - ob->mutant.count;
		if (!--ob->mutant.count) { ob->mutant.owner = NULL; if (ob->sh) shared_free(ob, false); ob_signal(ob); }
	}
	unlock();
	ob_put(ob);
	return st;
}

static MSABI NTSTATUS NtQueryMutant(HANDLE h, int cls, void *buf, uint32_t len, uint32_t *ret)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, OB_MUTANT, &ob);
	if (st) return st;
	if (len < 8) st = STATUS_INFO_LENGTH_MISMATCH;
	else {
		*(int *)buf = 1 - ob->mutant.count;
		((uint8_t *)buf)[4] = ob->mutant.owner == self;
		((uint8_t *)buf)[5] = ob->mutant.abandoned;
		if (ret) *ret = 8;
	}
	ob_put(ob);
	(void)cls;
	return st;
}

void mutants_abandon(struct thread *t)
{
	lock();
	for (int i = 0; i < handle_count(); i++) {
		struct object *ob = i < nslots ? slots[i].ob : sent[i - nslots].ob;
		if (!ob || ob->type != OB_MUTANT || ob->mutant.owner != t) continue;
		ob->mutant.owner = NULL; ob->mutant.count = 0;
		if (ob->sh) shared_free(ob, true); else ob->mutant.abandoned = true;
		ob_signal(ob);
	}
	unlock();
}

static MSABI NTSTATUS NtCreateSemaphore(HANDLE *out, uint32_t access, OBJECT_ATTRIBUTES *oa, int count, int max)
{
	if (max <= 0 || count < 0 || count > max) return STATUS_INVALID_PARAMETER;
	struct object *ob = ob_new(OB_SEMAPHORE);
	ob->sema.count = count;
	ob->sema.max = max;
	return named(&ob, oa, access, out);
}

static MSABI NTSTATUS NtOpenSemaphore(HANDLE *out, uint32_t access, OBJECT_ATTRIBUTES *oa) { return open_named(out, access, oa, OB_SEMAPHORE); }

static MSABI NTSTATUS NtReleaseSemaphore(HANDLE h, int n, int *prev)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, OB_SEMAPHORE, &ob);
	if (st) return st;
	lock();
	if (n <= 0) st = STATUS_INVALID_PARAMETER;
	else if (ob->sh) { if (shared_release(ob, n, prev)) ob_signal(ob); else st = STATUS_SEMAPHORE_LIMIT_EXCEEDED; }
	else if (n > ob->sema.max - ob->sema.count) st = STATUS_SEMAPHORE_LIMIT_EXCEEDED;
	else {
		if (prev) *prev = ob->sema.count;
		ob->sema.count += n;
		ob_signal(ob);
	}
	unlock();
	ob_put(ob);
	return st;
}

static MSABI NTSTATUS NtQuerySemaphore(HANDLE h, int cls, void *buf, uint32_t len, uint32_t *ret)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, OB_SEMAPHORE, &ob);
	if (st) return st;
	if (len < 8) st = STATUS_INFO_LENGTH_MISMATCH;
	else { int *b = buf; b[0] = ob->sh ? shared_count(ob) : ob->sema.count; b[1] = ob->sema.max; if (ret) *ret = 8; }
	ob_put(ob);
	(void)cls;
	return st;
}

static MSABI NTSTATUS NtCreateTimer(HANDLE *out, uint32_t access, OBJECT_ATTRIBUTES *oa, int type)
{
	struct object *ob = ob_new(OB_TIMER);
	ob->timer.manual = type == 0;
	return named(&ob, oa, access, out);
}

static MSABI NTSTATUS NtOpenTimer(HANDLE *out, uint32_t access, OBJECT_ATTRIBUTES *oa) { return open_named(out, access, oa, OB_TIMER); }

static void timer_unlink_apc(struct object *ob)
{
	struct thread *t = ob->timer.apcthread;
	if (!t) return;
	for (struct object **p = &t->apctimers; *p; p = &(*p)->timer.nextapc)
		if (*p == ob) { *p = ob->timer.nextapc; break; }
	ob->timer.apcthread = NULL;
	ob->timer.apc = NULL;
}

static MSABI NTSTATUS NtSetTimer(HANDLE h, const LARGE_INTEGER *due, void *apc, void *arg, BOOLEAN resume, int period, BOOLEAN *prev)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, OB_TIMER, &ob);
	(void)resume;
	if (st) return st;
	lock();
	if (prev) *prev = ob->signalled;
	timer_unlink_apc(ob);
	int64_t now = now_mono(), q = due->QuadPart;
	ob->signalled = 0;
	ob->timer.due = q <= 0 ? now - q : now + (q - now_real());
	if (ob->timer.due < 1) ob->timer.due = 1;
	ob->timer.period = period * 10000ll;
	if (apc) {
		ob->timer.apc = apc; ob->timer.apcarg = arg; ob->timer.apcthread = self;
		ob->timer.nextapc = self->apctimers; self->apctimers = ob;
	}
	ob_signal(ob);
	unlock();
	ob_put(ob);
	return st;
}

static MSABI NTSTATUS NtCancelTimer(HANDLE h, BOOLEAN *prev)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, OB_TIMER, &ob);
	if (st) return st;
	lock();
	if (prev) *prev = ob->signalled;
	timer_unlink_apc(ob);
	ob->timer.due = ob->timer.period = 0;
	unlock();
	ob_put(ob);
	return st;
}

static MSABI NTSTATUS NtQueryTimer(HANDLE h, int cls, void *buf, uint32_t len, uint32_t *ret)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, OB_TIMER, &ob);
	if (st) return st;
	if (len < 16) st = STATUS_INFO_LENGTH_MISMATCH;
	else { int64_t *b = buf; b[0] = ob->timer.due ? ob->timer.due - now_mono() : 0; b[1] = ob->signalled; if (ret) *ret = 16; }
	ob_put(ob);
	(void)cls;
	return st;
}

static MSABI NTSTATUS NtSignalAndWaitForSingleObject(HANDLE sig, HANDLE wait, BOOLEAN alertable, const LARGE_INTEGER *timeout)
{
	struct object *ob;
	NTSTATUS st = ob_ref(sig, 0, &ob);
	if (st) return st;
	enum obtype type = ob->type;
	ob_put(ob);
	if (type == OB_EVENT) st = NtSetEvent(sig, NULL);
	else if (type == OB_SEMAPHORE) st = NtReleaseSemaphore(sig, 1, NULL);
	else if (type == OB_MUTANT) st = NtReleaseMutant(sig, NULL);
	else st = STATUS_OBJECT_TYPE_MISMATCH;
	return st ? st : NtWaitForMultipleObjects(1, &wait, 1, alertable, timeout);
}

/* ---- completion ports --------------------------------------------------------- */

static MSABI NTSTATUS NtCreateIoCompletion(HANDLE *out, uint32_t access, OBJECT_ATTRIBUTES *oa, uint32_t threads_)
{
	struct object *ob = ob_new(OB_IOCP);
	(void)threads_;
	ob->iocp.tail = &ob->iocp.head;
	return named(&ob, oa, access, out);
}

void iocp_post(struct object *port, void *key, void *ctx, NTSTATUS st, uint64_t info)
{
	struct iopacket *p = calloc(1, sizeof *p);
	if (!p) return;
	*p = (struct iopacket){ NULL, key, ctx, st, info };
	*port->iocp.tail = p;
	port->iocp.tail = &p->next;
	port->iocp.count++;
	ob_signal(port);
}

static MSABI NTSTATUS NtSetIoCompletion(HANDLE h, void *key, void *ctx, NTSTATUS status, uint64_t info)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, OB_IOCP, &ob);
	if (st) return st;
	lock();
	iocp_post(ob, key, ctx, status, info);
	unlock();
	ob_put(ob);
	return st;
}

struct iocpinfo { void *key, *ctx; IO_STATUS_BLOCK io; };

static MSABI NTSTATUS NtRemoveIoCompletionEx(HANDLE h, struct iocpinfo *info, uint32_t n, uint32_t *got, const LARGE_INTEGER *timeout, BOOLEAN alertable)
{
	struct object *ob;
	uint32_t i = 0;
	NTSTATUS st = ob_ref(h, OB_IOCP, &ob);
	if (st) return st;
	if (!n) { ob_put(ob); return STATUS_INVALID_PARAMETER; }
	/* only as many threads wake as there are packets: each finds one that was kept for it */
	st = wait_for(&ob, 1, false, true, alertable, timeout);
	if (!st) {
		lock();
		ob->iocp.kept--;
		while (i < n && ob->iocp.count > ob->iocp.kept) {
			struct iopacket *p = ob->iocp.head;
			ob->iocp.head = p->next;
			if (!p->next) ob->iocp.tail = &ob->iocp.head;
			ob->iocp.count--;
			info[i++] = (struct iocpinfo){ p->key, p->ctx, { { p->status }, p->info } };
			free(p);
		}
		unlock();
	}
	if (st == STATUS_USER_APC) st = deliver_apcs();
	*got = i;
	ob_put(ob);
	return st;
}

static MSABI NTSTATUS NtRemoveIoCompletion(HANDLE h, void **key, void **ctx, IO_STATUS_BLOCK *io, const LARGE_INTEGER *timeout)
{
	struct iocpinfo i;
	uint32_t got;
	NTSTATUS st = NtRemoveIoCompletionEx(h, &i, 1, &got, timeout, 0);
	if (!st) { *key = i.key; *ctx = i.ctx; *io = i.io; }
	return st;
}

/* ---- fd handles ------------------------------------------------------------------ */

static MSABI NTSTATUS NtRtxFdToHandle(int fd, uint32_t access, uint32_t flags, HANDLE *out)
{
	if (flags & (RTX_FD_WAIT_READ | RTX_FD_WAIT_WRITE)) {
		int d = dup(fd);
		if (d < 0) return errno_status(errno);
		struct object *ob = ob_new(OB_FD);
		ob->fd.fd = d;
		ob->fd.flags = flags;
		*out = handle_new(ob, access, 0);
		return STATUS_SUCCESS;
	}
	NTSTATUS st = file_from_fd(fd, access, 0, out);
	struct object *ob;
	if (!st && (flags & RTX_FD_OVERLAPPED) && !ob_ref(*out, OB_FILE, &ob)) { ob->file.sync = false; ob_put(ob); }
	return st;
}

static MSABI NTSTATUS NtRtxHandleToFd(HANDLE h, uint32_t flags, int *out)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, 0, &ob);
	if (st) return st;
	int fd = ob->type == OB_FILE ? ob->file.fd : ob->type == OB_FD ? ob->fd.fd : -1;
	if (fd < 0) st = STATUS_OBJECT_TYPE_MISMATCH;
	else if (flags & RTX_FD_BORROW) *out = fd;
	else if ((*out = dup(fd)) < 0) st = errno_status(errno);
	ob_put(ob);
	return st;
}

static MSABI uint32_t NtRtxVersion(void) { return 1; }

static MSABI NTSTATUS NtQuerySystemTime(int64_t *t) { *t = now_real(); return STATUS_SUCCESS; }

static MSABI NTSTATUS NtQueryPerformanceCounter(int64_t *count, int64_t *freq)
{
	*count = now_mono();
	if (freq) *freq = 10000000;
	return STATUS_SUCCESS;
}

const struct call core_calls[] = {
#define C(n, f) { n, #f, f }
	C(0x000, NtRtxVersion), C(0x001, NtClose), C(0x002, NtDuplicateObject), C(0x003, NtQueryObject), C(0x004, NtSetInformationObject),
	C(0x005, NtWaitForSingleObject), C(0x006, NtWaitForMultipleObjects), C(0x007, NtSignalAndWaitForSingleObject),
	C(0x008, NtDelayExecution), C(0x009, NtYieldExecution),
	C(0x010, NtCreateEvent), C(0x011, NtOpenEvent), C(0x012, NtSetEvent), C(0x013, NtResetEvent), C(0x014, NtClearEvent),
	C(0x015, NtPulseEvent), C(0x016, NtQueryEvent),
	C(0x018, NtCreateMutant), C(0x019, NtOpenMutant), C(0x01a, NtReleaseMutant), C(0x01b, NtQueryMutant),
	C(0x01c, NtCreateSemaphore), C(0x01d, NtOpenSemaphore), C(0x01e, NtReleaseSemaphore), C(0x01f, NtQuerySemaphore),
	C(0x020, NtCreateTimer), C(0x021, NtOpenTimer), C(0x022, NtSetTimer), C(0x023, NtCancelTimer), C(0x024, NtQueryTimer),
	C(0x030, NtCreateIoCompletion), C(0x031, NtSetIoCompletion), C(0x032, NtRemoveIoCompletion), C(0x033, NtRemoveIoCompletionEx),
	C(0x0a0, NtQuerySystemTime), C(0x0a1, NtQueryPerformanceCounter),
	C(0x0f0, NtRtxFdToHandle), C(0x0f1, NtRtxHandleToFd),
	{ 0, NULL, NULL }
};
