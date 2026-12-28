/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * thread.c: NT threads on top of glibc threads: TEB and stack, suspend and
 * registers, APCs. A thread is stopped by a signal whose handler waits; it is
 * never stopped while it holds a lock of the stand-in or of glibc (may_stop()).
 */
#include "standin.h"
#include <dlfcn.h>
#include <sched.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <asm/prctl.h>
#include <linux/futex.h>

#define TEBSIZE 0x3000

extern void *exe_base;
static int threadcount;

static uint64_t header64(int off)
{
	uint8_t *b = exe_base;
	uint64_t v = 0;
	if (b) memcpy(&v, b + *(uint32_t *)(b + 0x3c) + 24 + off, g_wow ? 4 : 8);
	return v;
}

struct thread *thread_new(void)
{
	struct thread *t = calloc(1, sizeof *t);
	if (!t) die("out of memory");
	t->tid = gettid();
	t->pthread = pthread_self();
	t->eventfd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	t->apctail = &t->apcs;
	t->exit = 0x103;
	t->ob = ob_new(OB_THREAD);
	t->ob->thread = t;
	return t;
}

/* pages from the bottom: 1 reserved, 4 spare for the overflow handler, 1 guard, the rest */
static void stack_new(struct thread *t, uint64_t reserve)
{
	if (!reserve) reserve = header64(72);
	if (reserve < 0x40000) reserve = 0x40000;
	reserve = UP(reserve, GRAN);
	uint8_t *s = vm_alloc(0, reserve, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, MEM_PRIVATE);
	if (!s) die("no room for a stack of %lu bytes", reserve);
	mprotect(s, PAGE, PROT_NONE);
	vm_note_range(s, PAGE, 0);
	mprotect(s + 5 * PAGE, PAGE, PROT_NONE);
	vm_note_range(s + 5 * PAGE, PAGE, PAGE_READWRITE | PAGE_GUARD);
	t->stackbase = (uint64_t)s;
	t->stacksize = reserve;
}

void thread_enter(struct thread *t, void *teb)
{
	uint64_t *b = teb;
	t->teb = teb;
	self = t;
	altstack_init(t);
	if (g_wow) { wow_enter(t, teb); goto known; }
	b[1] = t->stackbase + t->stacksize;                     /* StackBase */
	b[2] = t->stackbase + 6 * PAGE;                         /* StackLimit */
	b[6] = (uint64_t)teb;                                   /* Self */
	b[8] = getpid();
	b[9] = t->tid;
	b[12] = (uint64_t)peb;
	b[0x1478 / 8] = t->stackbase;
	syscall(SYS_arch_prctl, ARCH_SET_GS, teb);
known:
	lock();
	t->next = threads;
	threads = t;
	threadcount++;
	unlock();
}

void thread_start(struct thread *t, uint64_t stack)
{
	void *teb = vm_alloc(0, TEBSIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, MEM_PRIVATE);
	stack_new(t, stack);
	thread_enter(t, teb);
	/* Windows programs start with x87 rounding to 53 bits (_control87 in Microsoft's C reference: _PC_53) */
	uint16_t cw = 0x27f;
	__asm__ volatile("fldcw %0" : : "m"(cw));
}

/*
 * May this thread stop where the signal found it? Not while it has a lock that
 * others will want: ours are counted, those of glibc and other ELF libraries are
 * not seen, so inside ELF code it stops only where it says that it waits (idle).
 * If not, it goes on and is asked again (stop_other). In an ELF library that
 * waits for a long time by itself it is stopped after all.
 */
static bool may_stop(struct thread *t, const ucontext_t *uc)
{
	const greg_t *g = uc->uc_mcontext.gregs;
	const uint8_t *ip = (const uint8_t *)g[REG_RIP];
	struct dl_find_object o;
	if ((g[REG_CSGSFS] & 0xffff) == 0x23 || t->idle) return true;
	if (t->held) return false;
	if (_dl_find_object((void *)ip, &o)) return true;               /* the program's own code */
	bool call = ip[0] == 0x0f && ip[1] == 0x05;                     /* a system call that would be started again */
	return t->hurry > 1 || (t->hurry && !(call && g[REG_RAX] == SYS_futex));
}

/* stop here while the suspend count says so; registers for NtGetContextThread in uc */
__attribute__((used)) void stop_handler(int sig, siginfo_t *si, void *ctx)
{
	struct thread *t = self;
	int e = errno, n;
	(void)sig; (void)si;
	if (!t || t->exit != 0x103 || !may_stop(t, ctx)) return;
	t->uc = ctx;
	/* looked at once more after the 0: who suspends it in between may have seen the 1 and not have sent a signal */
	do {
		while ((n = __atomic_load_n(&t->suspend, __ATOMIC_SEQ_CST)) > 0) {
			__atomic_store_n(&t->suspended, 1, __ATOMIC_SEQ_CST);
			futex_wake(&t->suspended, INT32_MAX);
			futex_wait(&t->suspend, n, NULL);
		}
		__atomic_store_n(&t->suspended, 0, __ATOMIC_SEQ_CST);
	} while (__atomic_load_n(&t->suspend, __ATOMIC_SEQ_CST) > 0);
	if (t->ending == 2) {                                           /* terminated from outside */
		thread_gone(t, t->endcode);
		syscall(SYS_exit, 0);
	}
	t->uc = NULL;
	errno = e;
}

/* ask t again and again until it has stopped (or ended, or may go on) */
static void stop_other(struct thread *t)
{
	int64_t start = now_mono(), pause = 500;                        /* 50 us, then longer */
	while (t->exit == 0x103 && (t->ending == 2 || t->suspend > 0) && (t->ending == 2 || !__atomic_load_n(&t->suspended, __ATOMIC_ACQUIRE))) {
		int64_t now = now_mono(), until = now + pause;
		struct timespec abs = { until / 10000000, until % 10000000 * 100 };
		t->hurry = now - start > 10000000 ? 2 : now - start > 2000000;
		tgkill(getpid(), t->tid, SIGSTOPME);
		if (self) self->idle = 1;
		futex_wait(&t->suspended, 0, &abs);
		if (self) self->idle = 0;
		if (pause < 50000) pause *= 2;
	}
	t->hurry = 0;
}

static void stop_self(void)
{
	self->idle = 1;
	tgkill(getpid(), self->tid, SIGSTOPME);
	self->idle = 0;
}

void suspend_point(void)
{
	if (self && self->suspend > 0) stop_self();
}

static MSABI NTSTATUS NtSuspendThread(HANDLE h, uint32_t *prev)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, OB_THREAD, &ob);
	if (st) return st;
	struct thread *t = ob->thread;
	if (t->exit != 0x103) { ob_put(ob); return STATUS_THREAD_IS_TERMINATING; }
	lock();
	int old = __atomic_fetch_add(&t->suspend, 1, __ATOMIC_ACQ_REL);
	unlock();
	if (prev) *prev = old;
	/* the caller may look at the registers right away */
	if (t != self) stop_other(t);
	else if (!old) stop_self();
	ob_put(ob);
	return STATUS_SUCCESS;
}

static MSABI NTSTATUS NtResumeThread(HANDLE h, uint32_t *prev)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, OB_THREAD, &ob);
	if (st) return st;
	struct thread *t = ob->thread;
	lock();
	int old = t->suspend;
	if (old > 0) __atomic_store_n(&t->suspend, old - 1, __ATOMIC_RELEASE);
	unlock();
	if (old == 1) futex_wake(&t->suspend, INT32_MAX);
	if (prev) *prev = old;
	ob_put(ob);
	return STATUS_SUCCESS;
}

static const int gregmap[] = { REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI, REG_R8, REG_R9, REG_R10,
	REG_R11, REG_R12, REG_R13, REG_R14, REG_R15, REG_RIP };

void uc_to_context(const ucontext_t *uc, CONTEXT *c)
{
	const greg_t *g = uc->uc_mcontext.gregs;
	DWORD64 *r = &c->Rax;
	for (int i = 0; i < 17; i++) r[i] = g[gregmap[i]];
	c->EFlags = g[REG_EFL];
	c->SegCs = 0x33; c->SegSs = 0x2b; c->SegDs = c->SegEs = 0x2b; c->SegFs = 0x53; c->SegGs = 0x2b;
	if (uc->uc_mcontext.fpregs) {
		memcpy(c->FltSave, uc->uc_mcontext.fpregs, 512);
		memcpy(&c->MxCsr, c->FltSave + 24, 4);
	}
	c->ContextFlags = CONTEXT_ALL;
}

static void context_to_uc(const CONTEXT *c, ucontext_t *uc)
{
	greg_t *g = uc->uc_mcontext.gregs;
	const DWORD64 *r = &c->Rax;
	for (int i = 0; i < 17; i++) {
		bool control = i == 4 || i == 16;
		if (c->ContextFlags & (control ? 1 : 2)) g[gregmap[i]] = r[i];
	}
	if (c->ContextFlags & 1) g[REG_EFL] = (g[REG_EFL] & ~0xcd5ull) | (c->EFlags & 0xcd5);
	if ((c->ContextFlags & 8) && uc->uc_mcontext.fpregs) memcpy(uc->uc_mcontext.fpregs, c->FltSave, 416);
}

static NTSTATUS context_op(HANDLE h, CONTEXT *c, bool set)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, OB_THREAD, &ob);
	if (st) return st;
	struct thread *t = ob->thread;
	uint32_t flags = g_wow ? 0 : c->ContextFlags;
	if (t == self) {
		ob_put(ob);
		if (g_wow) return wow_context(t, NULL, c, set);
		if (set) restore_context(c);
		ucontext_t uc;
		getcontext(&uc);
		uc_to_context(&uc, c);
		c->ContextFlags = flags;
		return STATUS_SUCCESS;
	}
	uint32_t n;
	NtSuspendThread(h, &n);
	if (t->exit != 0x103 || !t->uc) st = STATUS_UNSUCCESSFUL;
	else if (g_wow) st = wow_context(t, t->uc, c, set);
	else if (set) context_to_uc(c, t->uc);
	else { uc_to_context(t->uc, c); c->ContextFlags = flags; }
	NtResumeThread(h, &n);
	ob_put(ob);
	return st;
}

static MSABI NTSTATUS NtGetContextThread(HANDLE h, CONTEXT *c) { return context_op(h, c, false); }
static MSABI NTSTATUS NtSetContextThread(HANDLE h, CONTEXT *c) { return context_op(h, c, true); }

/* ---- APCs, alerts --------------------------------------------------------- */

typedef void (MSABI *apcfn)(void *, void *, void *);

NTSTATUS deliver_apcs(void)
{
	struct thread *t = self;
	for (;;) {
		lock();
		struct apc *a = t->apcs;
		if (a && !(t->apcs = a->next)) t->apctail = &t->apcs;
		unlock();
		if (!a) return STATUS_USER_APC;
		struct apc c = *a;
		free(a);
		if (g_wow) wow_callback(c.routine, c.a1, c.a2, c.a3);
		else ((apcfn)c.routine)(c.a1, c.a2, c.a3);
	}
}

static void kick(struct thread *t)
{
	if (t->in_wait != 2) return;
	__atomic_store_n(&t->wake, 1, __ATOMIC_RELEASE);
	if (t->polling) { uint64_t one = 1; if (write(t->eventfd, &one, 8) < 0) return; }
	else futex_wake(&t->wake, 1);
}

void apc_queue(struct thread *t, void *routine, void *a1, void *a2, void *a3)
{
	struct apc *a = calloc(1, sizeof *a);
	if (!a) die("out of memory");
	*a = (struct apc){ NULL, routine, a1, a2, a3, NULL };
	lock();
	if (t->exit != 0x103) { unlock(); free(a); return; }            /* it ended: nobody runs it */
	*t->apctail = a;
	t->apctail = &a->next;
	kick(t);
	unlock();
}

static MSABI NTSTATUS NtQueueApcThread(HANDLE h, void *routine, void *a1, void *a2, void *a3)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, OB_THREAD, &ob);
	if (st) return st;
	if (ob->thread->exit != 0x103) st = STATUS_UNSUCCESSFUL;
	else apc_queue(ob->thread, routine, a1, a2, a3);
	ob_put(ob);
	return st;
}

static MSABI NTSTATUS NtAlertThread(HANDLE h)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, OB_THREAD, &ob);
	if (st) return st;
	lock();
	ob->thread->alerted = 1;
	kick(ob->thread);
	unlock();
	ob_put(ob);
	return st;
}

static MSABI NTSTATUS NtTestAlert(void)
{
	bool any = self->apcs != NULL;
	if (any) deliver_apcs();
	if (self->alerted) { self->alerted = 0; return STATUS_ALERTED; }
	return STATUS_SUCCESS;
}

static MSABI NTSTATUS NtWaitForAlertByThreadId(void *addr, const LARGE_INTEGER *timeout)
{
	struct thread *t = self;
	struct timespec abs;
	int64_t end = 0;
	(void)addr;
	if (timeout) {
		int64_t q = timeout->QuadPart;
		end = q <= 0 ? now_mono() - q : now_mono() + (q - now_real());
		abs = (struct timespec){ end / 10000000, end % 10000000 * 100 };
	}
	while (!__atomic_exchange_n(&t->alertid, 0, __ATOMIC_ACQ_REL)) {
		if (timeout && now_mono() >= end) return STATUS_TIMEOUT;
		t->idle = 1;
		futex_wait(&t->alertid, 0, timeout ? &abs : NULL);
		t->idle = 0;
	}
	return STATUS_ALERTED;
}

static MSABI NTSTATUS NtAlertThreadByThreadId(HANDLE tid)
{
	lock();
	struct thread *t = threads;
	while (t && t->tid != (int)(uintptr_t)tid) t = t->next;
	if (t) {
		__atomic_store_n(&t->alertid, 1, __ATOMIC_RELEASE);
		futex_wake(&t->alertid, 1);
	}
	unlock();
	return t ? STATUS_SUCCESS : STATUS_INVALID_CID;
}

/* ---- start, end, information ------------------------------------------------- */

static MSABI NTSTATUS NtRtxAttachThread(RTX_ATTACH *a)
{
	if (self) return STATUS_INVALID_PARAMETER;
	struct thread *t = thread_new();
	t->start = a->start;
	if (a->flags & RTX_ATTACH_SUSPENDED) t->suspend = 1;
	if (a->flags & RTX_ATTACH_NO_STACK) thread_enter(t, vm_alloc(0, TEBSIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, MEM_PRIVATE));
	else thread_start(t, a->stack_reserve);
	a->teb = t->teb;
	a->pid = (void *)(uintptr_t)getpid();
	a->tid = (void *)(uintptr_t)t->tid;
	ob_get(t->ob);
	HANDLE h = handle_new(t->ob, 0x1fffff, 0);
	__atomic_store_n(&a->thread, h, __ATOMIC_RELEASE);
	futex_wake((int *)&a->thread, INT32_MAX);
	suspend_point();
	return STATUS_SUCCESS;
}

void thread_gone(struct thread *t, NTSTATUS code)
{
	mutants_abandon(t);
	lock();
	for (struct thread **p = &threads; *p; p = &(*p)->next) if (*p == t) { *p = t->next; break; }
	threadcount--;
	for (struct object *o = t->apctimers; o; o = o->timer.nextapc) { o->timer.apcthread = NULL; o->timer.apc = NULL; }
	__atomic_store_n(&t->exit, code, __ATOMIC_RELEASE);
	t->ob->signalled = 1;
	ob_signal(t->ob);
	__atomic_store_n(&t->suspended, 1, __ATOMIC_RELEASE);
	unlock();
	futex_wake(&t->suspended, INT32_MAX);
	close(t->eventfd);
}

void thread_leave(struct thread *t)
{
	void *teb = t->teb, *stack = (void *)t->stackbase;
	stack_t off = { .ss_flags = SS_DISABLE };
	self = NULL;
	syscall(SYS_arch_prctl, ARCH_SET_GS, 0);
	sigaltstack(&off, NULL);
	munmap(t->altstack, 0x10000);
	vm_forget(teb);
	if (stack) vm_forget(stack);
	ob_put(t->ob);
}

/* true: the caller ends it; else another thread does, wait for that */
static bool may_end(struct thread *t)
{
	/* the 2 of whoever terminates it stays: stop_other() reads it meanwhile */
	int not = 0;
	if (__atomic_compare_exchange_n(&t->ending, &not, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return true;
	t->idle = 1;
	for (;;) pause();
}

static MSABI NTSTATUS NtRtxDetachThread(NTSTATUS code)
{
	struct thread *t = self;
	bool last = threadcount == 1;
	may_end(t);
	thread_gone(t, code);
	thread_leave(t);
	if (last) _exit(code);          /* the process ends with its last thread */
	return STATUS_SUCCESS;
}

static MSABI NTSTATUS NtTerminateThread(HANDLE h, NTSTATUS code)
{
	struct object *ob;
	if (!h) h = (HANDLE)-2;
	NTSTATUS st = ob_ref(h, OB_THREAD, &ob);
	if (st) return st;
	struct thread *t = ob->thread;
	if (t == self) {
		bool last = threadcount == 1;
		may_end(t);
		thread_gone(t, code);
		if (last) _exit(code);
		if (g_wow) wow_leave();
		syscall(SYS_exit, 0);
	}
	t->endcode = code;
	int not = 0;
	if (__atomic_compare_exchange_n(&t->ending, &not, 2, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		/* one that is suspended has to come out of its handler first */
		__atomic_store_n(&t->suspend, 0, __ATOMIC_RELEASE);
		futex_wake(&t->suspend, INT32_MAX);
		stop_other(t);
	}
	ob_put(ob);
	return st;
}

static MSABI NTSTATUS NtOpenThread(HANDLE *out, uint32_t access, OBJECT_ATTRIBUTES *oa, CLIENT_ID *id)
{
	(void)oa;
	lock();
	struct thread *t = threads;
	while (t && t->tid != (int)(uintptr_t)id->UniqueThread) t = t->next;
	if (t) ob_get(t->ob);
	unlock();
	if (!t) return STATUS_INVALID_CID;
	*out = handle_new(t->ob, access, oa ? oa->Attributes : 0);
	return STATUS_SUCCESS;
}

static NTSTATUS query_times(struct thread *t, int64_t *b)
{
	clockid_t c;
	struct timespec ts = { 0, 0 };
	if (t->exit == 0x103 && !pthread_getcpuclockid(t->pthread, &c)) clock_gettime(c, &ts);
	b[0] = now_real(); b[1] = t->exit == 0x103 ? 0 : now_real(); b[2] = 0;
	b[3] = ts.tv_sec * 10000000ll + ts.tv_nsec / 100;
	return STATUS_SUCCESS;
}

static uint64_t affinity(int tid)
{
	cpu_set_t s;
	uint64_t m = 0;
	if (sched_getaffinity(tid, sizeof s, &s)) return 1;
	for (int i = 0; i < 64; i++) if (CPU_ISSET(i, &s)) m |= 1ull << i;
	return m;
}

static MSABI NTSTATUS NtQueryInformationThread(HANDLE h, int cls, void *buf, uint32_t len, uint32_t *ret)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, OB_THREAD, &ob);
	if (st) return st;
	struct thread *t = ob->thread;
	uint32_t need = 0;
	switch (cls) {
	case 0: {
		struct { NTSTATUS exit; void *teb; CLIENT_ID id; uint64_t aff; int prio, base; } *b = buf;
		need = sizeof *b;
		if (len < need) break;
		b->exit = t->exit; b->teb = t->teb;
		b->id = (CLIENT_ID){ (void *)(uintptr_t)getpid(), (void *)(uintptr_t)t->tid };
		b->aff = affinity(t->tid); b->prio = 8 + t->prio; b->base = t->prio;
		break;
	}
	case 1: need = 32; if (len >= need) query_times(t, buf); break;
	case 9: need = 8; if (len >= need) *(void **)buf = t->start; break;
	case 12: need = 4; if (len >= need) *(uint32_t *)buf = threadcount == 1; break;
	case 17: need = 1; if (len >= need) *(uint8_t *)buf = 0; break;
	case 20: need = 4; if (len >= need) *(uint32_t *)buf = t->exit != 0x103; break;
	case 30: need = 16; if (len >= need) { memset(buf, 0, 16); *(uint64_t *)buf = affinity(t->tid); } break;
	case 38: {
		uint32_t n = 0;
		while (t->name && t->name[n]) n++;
		need = 16 + n * 2;
		if (len < need) break;
		UNICODE_STRING *u = buf;
		u->Length = u->MaximumLength = n * 2;
		u->Buffer = (WCHAR *)(u + 1);
		if (n) memcpy(u->Buffer, t->name, n * 2);
		break;
	}
	default: ob_put(ob); return STATUS_INVALID_INFO_CLASS;
	}
	if (ret) *ret = need;
	ob_put(ob);
	return len < need ? (cls == 38 ? STATUS_BUFFER_TOO_SMALL : STATUS_INFO_LENGTH_MISMATCH) : STATUS_SUCCESS;
}

static void thread_name(struct thread *t, const UNICODE_STRING *u)
{
	char n[64];
	utf16_utf8(u->Buffer, u->Length / 2, n, sizeof n);
	n[15] = 0;
	pthread_setname_np(t->pthread, n);
	WCHAR *w = calloc(u->Length / 2 + 1, 2);
	memcpy(w, u->Buffer, u->Length);
	free(t->name);
	t->name = w;
}

static MSABI NTSTATUS NtSetInformationThread(HANDLE h, int cls, void *buf, uint32_t len)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, OB_THREAD, &ob);
	(void)len;
	if (st) return st;
	struct thread *t = ob->thread;
	switch (cls) {
	case 3: t->prio = *(int *)buf; break;
	case 9: t->start = *(void **)buf; break;
	case 4: case 30: {
		cpu_set_t s;
		CPU_ZERO(&s);
		for (int i = 0; i < 64; i++) if (*(uint64_t *)buf >> i & 1) CPU_SET(i, &s);
		if (sched_setaffinity(t->tid, sizeof s, &s)) st = STATUS_INVALID_PARAMETER;
		break;
	}
	case 38: thread_name(t, buf); break;
	case 5: case 13: case 14: case 17: case 33: break;
	default: st = STATUS_INVALID_INFO_CLASS;
	}
	ob_put(ob);
	return st;
}

/* freeze every other thread for good: the process is ending */
void threads_stop(void)
{
	for (struct thread *t; ; ) {
		lock();
		for (t = threads; t && (t == self || t->frozen); t = t->next) ;
		if (t) { t->frozen = true; t->suspend++; ob_get(t->ob); }
		unlock();
		if (!t) return;
		stop_other(t);
		ob_put(t->ob);
	}
}

/* ---- Ctrl+C and the like: a thread of the program calls its handlers, here they are only counted ---- */

static int32_t *volatile sigcounts;

__attribute__((used)) void count_handler(int sig, siginfo_t *si, void *ctx)
{
	int32_t *c = sigcounts;
	int e = errno;
	(void)si; (void)ctx;
	__atomic_add_fetch(&c[sig == SIGINT ? 0 : sig == SIGQUIT ? 1 : 2], 1, __ATOMIC_SEQ_CST);
	__atomic_add_fetch(&c[3], 1, __ATOMIC_SEQ_CST);
	syscall(SYS_futex, &c[3], FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
	errno = e;
}

static MSABI NTSTATUS NtRtxSignal(uint32_t sig, uint32_t what, int32_t *counts)
{
	struct sigaction sa = { .sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK }, old;
	if ((sig != SIGINT && sig != SIGQUIT && sig != SIGHUP && sig != SIGTERM) || what > RTX_SIG_COUNT || (what == RTX_SIG_COUNT && !counts)) return STATUS_INVALID_PARAMETER;
	if (what == RTX_SIG_COUNT) {
		/* nohup: the program is to outlive its terminal */
		if (sig == SIGHUP && !sigaction(sig, NULL, &old) && !(old.sa_flags & SA_SIGINFO) && old.sa_handler == SIG_IGN) return STATUS_SUCCESS;
		sigcounts = counts;
		sa.sa_sigaction = sig_count;
		sigaddset(&sa.sa_mask, SIGSTOPME);
	} else {
		sa.sa_flags = 0;
		sa.sa_handler = what == RTX_SIG_IGNORE ? SIG_IGN : SIG_DFL;
	}
	return sigaction(sig, &sa, NULL) ? errno_status(errno) : STATUS_SUCCESS;
}

void threads_init(void)
{
	struct sigaction sa = { .sa_sigaction = sig_stop, .sa_flags = SA_SIGINFO | SA_RESTART };
	sigaction(SIGSTOPME, &sa, NULL);
}

const struct call thread_calls[] = {
#define C(n, f) { n, #f, f }
	C(0x028, NtWaitForAlertByThreadId), C(0x029, NtAlertThreadByThreadId), C(0x02a, NtAlertThread), C(0x02b, NtTestAlert),
	C(0x061, NtOpenThread), C(0x062, NtTerminateThread), C(0x063, NtSuspendThread), C(0x064, NtResumeThread),
	C(0x065, NtGetContextThread), C(0x066, NtSetContextThread), C(0x067, NtQueryInformationThread), C(0x068, NtSetInformationThread),
	C(0x069, NtQueueApcThread), C(0x06c, NtRtxAttachThread), C(0x06d, NtRtxDetachThread), C(0x0f4, NtRtxSignal),
	{ 0, NULL, NULL }
};
