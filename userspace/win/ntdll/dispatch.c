/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * dispatch.c: from an exception to its handler: vectored handlers, the walk
 * over the frames, unwinding, and the C language handler (__try, __finally)
 * as described in the Microsoft C++ and SDK documentation.
 */
#include "ntdll.h"
#include <setjmp.h>

#include "seh.h"

#ifdef _WIN64
/* entry.S */
int call_handler(EXCEPTION_RECORD *, void *, CONTEXT *, DISPATCHER_CONTEXT *);
int call_unwind_handler(EXCEPTION_RECORD *, void *, CONTEXT *, DISPATCHER_CONTEXT *);
int call_filter(void *, EXCEPTION_POINTERS *, void *);
void context_jump(CONTEXT *) __attribute__((noreturn));
void call_consolidated(void *, EXCEPTION_RECORD *, CONTEXT *) __attribute__((noreturn));

#else
typedef void DISPATCHER_CONTEXT;
#endif

/* ---- vectored handlers --------------------------------------------------------- */

struct vec { LIST_ENTRY l; PVECTORED_EXCEPTION_HANDLER fn; };
static LIST_ENTRY vecs[2];              /* 0 = exception, 1 = continue handlers */
static RTL_SRWLOCK veclock;
static volatile LONG nvecs[2];

static struct vec *vec_add(int which, BOOL first, PVECTORED_EXCEPTION_HANDLER fn)
{
	struct vec *v = rx_alloc(sizeof *v);
	LIST_ENTRY *h = &vecs[which];
	if (!v) return NULL;
	v->fn = fn;
	RtlAcquireSRWLockExclusive(&veclock);
	if (!h->Flink) h->Flink = h->Blink = h;
	LIST_ENTRY *at = first ? h : h->Blink;
	v->l.Flink = at->Flink; v->l.Blink = at; at->Flink->Blink = &v->l; at->Flink = &v->l;
	nvecs[which]++;
	RtlReleaseSRWLockExclusive(&veclock);
	return v;
}

static ULONG vec_del(int which, void *p)
{
	struct vec *v = p;
	ULONG hit = 0;
	RtlAcquireSRWLockExclusive(&veclock);
	for (LIST_ENTRY *e = vecs[which].Flink; e && e != &vecs[which]; e = e->Flink)
		if ((void *)e == p) { v->l.Flink->Blink = v->l.Blink; v->l.Blink->Flink = v->l.Flink; nvecs[which]--; hit = 1; break; }
	RtlReleaseSRWLockExclusive(&veclock);
	if (hit) rx_free(v);
	return hit;
}

EXPORT PVOID NTAPI RtlAddVectoredExceptionHandler(ULONG first, PVECTORED_EXCEPTION_HANDLER fn) { return vec_add(0, first, fn); }
EXPORT PVOID NTAPI RtlAddVectoredContinueHandler(ULONG first, PVECTORED_EXCEPTION_HANDLER fn) { return vec_add(1, first, fn); }
EXPORT ULONG NTAPI RtlRemoveVectoredExceptionHandler(PVOID h) { return vec_del(0, h); }
EXPORT ULONG NTAPI RtlRemoveVectoredContinueHandler(PVOID h) { return vec_del(1, h); }

static BOOL vec_call(int which, EXCEPTION_RECORD *r, CONTEXT *c)
{
	EXCEPTION_POINTERS p = { r, c };
	if (!nvecs[which]) return FALSE;
	/* a handler may add or remove handlers: work on a copy, outside the lock */
	PVECTORED_EXCEPTION_HANDLER fn[64];
	int n = 0;
	RtlAcquireSRWLockShared(&veclock);
	for (LIST_ENTRY *e = vecs[which].Flink; e != &vecs[which] && n < 64; e = e->Flink) fn[n++] = ((struct vec *)e)->fn;
	RtlReleaseSRWLockShared(&veclock);
	for (int i = 0; i < n; i++) if (fn[i](&p) == EXCEPTION_CONTINUE_EXECUTION) return TRUE;
	return FALSE;
}

/* ---- the walk ----------------------------------------------------------------------- */

#ifdef _WIN64
static BOOL on_stack(ULONG64 sp)
{
	PTEB t = rx_teb();
	return sp >= (ULONG64)t->DeallocationStack && sp < (ULONG64)t->NtTib.StackBase && !(sp & 7);
}

#endif

void raise_code(NTSTATUS code, EXCEPTION_RECORD *cause)
{
	EXCEPTION_RECORD r = { .ExceptionCode = code, .ExceptionFlags = EXCEPTION_NONCONTINUABLE, .ExceptionRecord = cause };
	RtlRaiseException(&r);
}

#ifdef _WIN64
static void leaf(CONTEXT *c) { c->Rip = *(ULONG64 *)c->Rsp; c->Rsp += 8; }

/* TRUE: go on with *ctx */
static BOOL walk(EXCEPTION_RECORD *rec, CONTEXT *ctx)
{
	CONTEXT c = *ctx;
	ULONG64 nested = 0;
	while (c.Rip && on_stack(c.Rsp)) {
		DISPATCHER_CONTEXT d;
		DWORD64 base, frame;
		void *data;
		ULONG64 pc = c.Rip;
		RUNTIME_FUNCTION *f = RtlLookupFunctionEntry(pc, &base, NULL);
		if (!f) { leaf(&c); continue; }
		PEXCEPTION_ROUTINE h = RtlVirtualUnwind(UNW_FLAG_EHANDLER, base, pc, f, &c, &data, &frame, NULL);
		if (!on_stack(frame)) { rec->ExceptionFlags |= EH_STACK_BAD; break; }
		if (!h) continue;
		d = (DISPATCHER_CONTEXT){ .ControlPc = pc, .ImageBase = base, .FunctionEntry = f, .EstablisherFrame = frame, .ContextRecord = &c,
			.LanguageHandler = h, .HandlerData = data };
		for (BOOL again = TRUE; again; ) {
			again = FALSE;
			int r = call_handler(rec, (void *)frame, ctx, &d);
			if (nested == frame) { rec->ExceptionFlags &= ~EH_NESTED; nested = 0; }
			switch (r) {
			case ExceptionContinueExecution:
				if (rec->ExceptionFlags & EXCEPTION_NONCONTINUABLE) raise_code(STATUS_NONCONTINUABLE_EXCEPTION, rec);
				return TRUE;
			case ExceptionContinueSearch: break;
			case ExceptionNestedException:
				rec->ExceptionFlags |= EH_NESTED;
				if (d.EstablisherFrame > nested) nested = d.EstablisherFrame;
				break;
			case ExceptionCollidedUnwind:
				/* raised in a termination handler: go on behind that handler, in its frame */
				frame = d.EstablisherFrame;
				c = *d.ContextRecord;
				RtlVirtualUnwind(0, d.ImageBase, d.ControlPc, d.FunctionEntry, &c, &data, &frame, NULL);
				frame = d.EstablisherFrame;
				d.ContextRecord = &c;
				again = TRUE;
				break;
			default: raise_code(STATUS_INVALID_DISPOSITION, rec);
			}
		}
	}
	return FALSE;
}

#endif

EXPORT BOOLEAN NTAPI RtlDispatchException(EXCEPTION_RECORD *rec, CONTEXT *ctx)
{
	if (g_trace & TRACE_EXC) {
		RtxLog("exception %08x at %p, %u args: %p %p", rec->ExceptionCode, rec->ExceptionAddress, rec->NumberParameters, rec->ExceptionInformation[0], rec->ExceptionInformation[1]);
		if (rec->ExceptionCode != 0xe06d7363 && rec->ExceptionCode != 0x20474343) dump_stack(ctx);
	}
	if (vec_call(0, rec, ctx) || walk(rec, ctx)) { vec_call(1, rec, ctx); return TRUE; }
	vec_call(1, rec, ctx);
	return FALSE;
}

/* from KiUserExceptionDispatcher */
void exception_begin(EXCEPTION_RECORD *rec, CONTEXT *ctx)
{
	if (RtlDispatchException(rec, ctx)) NtContinue(ctx, FALSE);
	NtRaiseException(rec, ctx, FALSE);
	NtTerminateProcess(NtCurrentProcess(), rec->ExceptionCode);
}

#ifdef _WIN64
/* a handler of a handler: see call_handler in entry.S. frame + 0x20 holds the dispatcher context */
int nested_handler(EXCEPTION_RECORD *rec, void *frame, CONTEXT *ctx, DISPATCHER_CONTEXT *d)
{
	(void)ctx;
	if (rec->ExceptionFlags & EH_UNWIND_ANY) return ExceptionContinueSearch;
	d->EstablisherFrame = (*(DISPATCHER_CONTEXT **)((BYTE *)frame + 0x20))->EstablisherFrame;
	return ExceptionNestedException;
}

int collided_handler(EXCEPTION_RECORD *rec, void *frame, CONTEXT *ctx, DISPATCHER_CONTEXT *d)
{
	(void)ctx; (void)rec;
	ULONG64 target = d->TargetIp;
	*d = **(DISPATCHER_CONTEXT **)((BYTE *)frame + 0x20);
	d->TargetIp = target;
	return ExceptionCollidedUnwind;
}

/* ---- unwinding --------------------------------------------------------------------------- */

EXPORT VOID NTAPI RtlUnwindEx(PVOID target, PVOID ip, EXCEPTION_RECORD *rec, PVOID value, CONTEXT *c, PUNWIND_HISTORY_TABLE history)
{
	EXCEPTION_RECORD own;
	CONTEXT up;
	DWORD64 base, frame = 0;
	void *data;
	RtlCaptureContext(c);
	/* start with the caller of this function */
	RUNTIME_FUNCTION *f = RtlLookupFunctionEntry(c->Rip, &base, NULL);
	if (f) RtlVirtualUnwind(0, base, c->Rip, f, c, &data, &frame, NULL);
	if (!rec) {
		own = (EXCEPTION_RECORD){ .ExceptionCode = STATUS_UNWIND, .ExceptionAddress = (void *)c->Rip };
		rec = &own;
	}
	rec->ExceptionFlags |= EH_UNWINDING | (target ? 0 : EH_EXIT_UNWIND);
	for (;;) {
		ULONG64 pc = c->Rip;
		if (!pc || !on_stack(c->Rsp)) {
			if (target) raise_code(STATUS_BAD_STACK, rec);
			NtRaiseException(rec, c, FALSE);
		}
		f = RtlLookupFunctionEntry(pc, &base, NULL);
		if (!f) { if (c->Rsp == (ULONG64)target) break; leaf(c); continue; }
		up = *c;
		PEXCEPTION_ROUTINE h = RtlVirtualUnwind(UNW_FLAG_UHANDLER, base, pc, f, &up, &data, &frame, NULL);
		if (!on_stack(frame) || (target && frame > (ULONG64)target)) raise_code(STATUS_BAD_STACK, rec);
		if (frame == (ULONG64)target) rec->ExceptionFlags |= EH_TARGET;
		if (h) {
			DISPATCHER_CONTEXT d = { .ControlPc = pc, .ImageBase = base, .FunctionEntry = f, .EstablisherFrame = frame, .TargetIp = (ULONG64)ip,
				.ContextRecord = c, .LanguageHandler = h, .HandlerData = data, .HistoryTable = history };
			for (BOOL again = TRUE; again; ) {
				again = FALSE;
				c->Rax = (ULONG64)value;
				int r = call_unwind_handler(rec, (void *)frame, c, &d);
				rec->ExceptionFlags &= ~EH_COLLIDED;
				if (r == ExceptionContinueSearch) break;
				if (r != ExceptionCollidedUnwind) raise_code(STATUS_INVALID_DISPOSITION, rec);
				/* an earlier unwind stopped in this frame: take it over from there */
				if (d.ContextRecord != c) *c = *d.ContextRecord;
				up = *c;
				frame = d.EstablisherFrame;
				RtlVirtualUnwind(0, d.ImageBase, d.ControlPc, d.FunctionEntry, &up, &data, &frame, NULL);
				frame = d.EstablisherFrame;
				d.ContextRecord = c;
				d.TargetIp = (ULONG64)ip;
				rec->ExceptionFlags |= EH_COLLIDED;
				if (frame == (ULONG64)target) rec->ExceptionFlags |= EH_TARGET;
				again = TRUE;
			}
		}
		if (frame == (ULONG64)target) break;
		*c = up;
	}
	c->Rax = (ULONG64)value;
	if (rec->ExceptionCode != (DWORD)STATUS_UNWIND_CONSOLIDATE) c->Rip = (ULONG64)ip;
	RtlRestoreContext(c, rec);
}

EXPORT VOID NTAPI RtlUnwind(PVOID target, PVOID ip, PEXCEPTION_RECORD rec, PVOID value)
{
	CONTEXT c;
	RtlUnwindEx(target, ip, rec, value, &c, NULL);
}

static void from_jumpbuf(CONTEXT *c, const _JUMP_BUFFER *b)
{
	c->Rbx = b->Rbx; c->Rsp = b->Rsp; c->Rbp = b->Rbp; c->Rsi = b->Rsi; c->Rdi = b->Rdi;
	c->R12 = b->R12; c->R13 = b->R13; c->R14 = b->R14; c->R15 = b->R15; c->Rip = b->Rip;
	c->MxCsr = b->MxCsr;
	c->FltSave.MxCsr = b->MxCsr;
	c->FltSave.ControlWord = b->FpCsr;
	memcpy(&c->Xmm6, &b->Xmm6, 10 * sizeof(M128A));
}

EXPORT VOID __cdecl RtlRestoreContext(PCONTEXT c, PEXCEPTION_RECORD rec)
{
	if (rec && rec->ExceptionCode == (DWORD)STATUS_LONGJUMP && rec->NumberParameters >= 1) from_jumpbuf(c, (const _JUMP_BUFFER *)rec->ExceptionInformation[0]);
	else if (rec && rec->ExceptionCode == (DWORD)STATUS_UNWIND_CONSOLIDATE && rec->NumberParameters >= 1) {
		struct { CONTEXT c; ULONG64 mach[6]; } f;
		f.c = *c;
		f.mach[0] = c->Rip; f.mach[1] = c->SegCs; f.mach[2] = c->EFlags; f.mach[3] = c->Rsp; f.mach[4] = c->SegSs;
		call_consolidated((void *)rec->ExceptionInformation[0], rec, &f.c);
	}
	context_jump(c);
}

EXPORT VOID NTAPI RtlRaiseException(EXCEPTION_RECORD *rec)
{
	CONTEXT c;
	DWORD64 base, frame;
	void *data;
	RtlCaptureContext(&c);
	/* the exception happened in the caller, not here */
	RUNTIME_FUNCTION *f = RtlLookupFunctionEntry(c.Rip, &base, NULL);
	if (f) RtlVirtualUnwind(0, base, c.Rip, f, &c, &data, &frame, NULL);
	rec->ExceptionAddress = (void *)c.Rip;
	/* no debugger can be attached: dispatch here and save two trips through the kernel */
	if (RtlDispatchException(rec, &c)) NtContinue(&c, FALSE);
	NtRaiseException(rec, &c, FALSE);
}

#endif

EXPORT VOID NTAPI RtlRaiseStatus(NTSTATUS s)
{
	EXCEPTION_RECORD r = { .ExceptionCode = s, .ExceptionFlags = EXCEPTION_NONCONTINUABLE };
	RtlRaiseException(&r);
}

#ifdef _WIN64
/* ---- __try / __except / __finally ------------------------------------------------------------ */

typedef void (*finally_fn)(BOOLEAN abnormal, void *frame);

EXPORT int __cdecl __C_specific_handler(EXCEPTION_RECORD *rec, void *frame, CONTEXT *ctx, DISPATCHER_CONTEXT *d)
{
	const SCOPE_TABLE_AMD64 *t = d->HandlerData;
	ULONG pc = d->ControlPc - d->ImageBase;
	ULONG i = d->ScopeIndex;
	if (!(rec->ExceptionFlags & EH_UNWIND_ANY)) {
		EXCEPTION_POINTERS p = { rec, ctx };
		for (; i < t->Count; i++) {
			if (pc < t->ScopeRecord[i].BeginAddress || pc >= t->ScopeRecord[i].EndAddress || !t->ScopeRecord[i].JumpTarget) continue;
			ULONG h = t->ScopeRecord[i].HandlerAddress;
			int r = h == 1 ? EXCEPTION_EXECUTE_HANDLER : call_filter((void *)(d->ImageBase + h), &p, frame);
			if (r < 0) return ExceptionContinueExecution;
			if (r > 0) RtlUnwindEx(frame, (void *)(d->ImageBase + t->ScopeRecord[i].JumpTarget), rec, (void *)(ULONG_PTR)rec->ExceptionCode, d->ContextRecord, d->HistoryTable);
		}
		return ExceptionContinueSearch;
	}
	ULONG64 target = d->TargetIp - d->ImageBase;
	for (; i < t->Count; i++) {
		ULONG a = t->ScopeRecord[i].BeginAddress, e = t->ScopeRecord[i].EndAddress, j = t->ScopeRecord[i].JumpTarget;
		if (pc < a || pc >= e) continue;
		if (rec->ExceptionFlags & EH_TARGET) {
			/* the target lies inside this scope, or is this very __except: its outer scopes stay */
			if (target >= a && target < e) break;
			if (j && target == j) break;
		}
		if (j) continue;
		d->ScopeIndex = i + 1;
		((finally_fn)(d->ImageBase + t->ScopeRecord[i].HandlerAddress))(TRUE, frame);
	}
	return ExceptionContinueSearch;
}

#endif

/* ---- the last handler: RtlUserThreadStart has it ------------------------------------------------ */

static PTOP_LEVEL_EXCEPTION_FILTER top_filter;

EXPORT VOID NTAPI RtlSetUnhandledExceptionFilter(PTOP_LEVEL_EXCEPTION_FILTER f) { top_filter = f; }

int last_handler(EXCEPTION_RECORD *rec, void *frame, CONTEXT *ctx, DISPATCHER_CONTEXT *d)
{
	EXCEPTION_POINTERS p = { rec, ctx };
	(void)frame; (void)d;
	if (rec->ExceptionFlags & EH_UNWIND_ANY) return ExceptionContinueSearch;
	LONG r = top_filter ? top_filter(&p) : EXCEPTION_CONTINUE_SEARCH;
	if (r == EXCEPTION_CONTINUE_EXECUTION) return ExceptionContinueExecution;
	if (r == EXCEPTION_EXECUTE_HANDLER) NtTerminateProcess(NtCurrentProcess(), rec->ExceptionCode);
	RtxLog("unhandled exception %08x at %p, args %p %p", rec->ExceptionCode, rec->ExceptionAddress, rec->ExceptionInformation[0], rec->ExceptionInformation[1]);
	dump_stack(ctx);
	return ExceptionContinueSearch;
}
