/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * seh32.c: exceptions of 32-bit programs. Handlers are a list on the stack that
 * starts at fs:[0]; there are no tables. The rest is in dispatch.c.
 */
#include "ntdll.h"
#include "seh.h"

typedef EXCEPTION_REGISTRATION_RECORD reg_t;
#define LAST ((reg_t *)-1)

int call_handler32(EXCEPTION_RECORD *, reg_t *, CONTEXT *, void *, PEXCEPTION_ROUTINE, void *);
void functable_add_module(struct module *m) { (void)m; }
void functable_del_module(struct module *m) { (void)m; }

static int nested_handler32(EXCEPTION_RECORD *rec, reg_t *frame, CONTEXT *ctx, reg_t **d)
{
	(void)ctx;
	if (rec->ExceptionFlags & EH_UNWIND_ANY) return ExceptionContinueSearch;
	*d = ((reg_t **)frame)[2];
	return ExceptionNestedException;
}

static int collided_handler32(EXCEPTION_RECORD *rec, reg_t *frame, CONTEXT *ctx, reg_t **d)
{
	(void)ctx;
	if (!(rec->ExceptionFlags & EH_UNWIND_ANY)) return ExceptionContinueSearch;
	*d = ((reg_t **)frame)[2];
	return ExceptionCollidedUnwind;
}

static BOOL good_frame(const reg_t *f)
{
	PTEB t = rx_teb();
	return (ULONG_PTR)f >= (ULONG_PTR)t->DeallocationStack && (ULONG_PTR)(f + 1) <= (ULONG_PTR)t->NtTib.StackBase && !((ULONG_PTR)f & 3);
}

/* TRUE: go on with *ctx */
BOOL walk(EXCEPTION_RECORD *rec, CONTEXT *ctx)
{
	reg_t *nested = NULL, *d;
	for (reg_t *f = rx_teb()->NtTib.ExceptionList; f != LAST; f = f->Next) {
		if (!good_frame(f)) { rec->ExceptionFlags |= EH_STACK_BAD; return FALSE; }
		int r = call_handler32(rec, f, ctx, &d, f->Handler, nested_handler32);
		if (f == nested) { rec->ExceptionFlags &= ~EH_NESTED; nested = NULL; }
		switch (r) {
		case ExceptionContinueExecution:
			if (rec->ExceptionFlags & EXCEPTION_NONCONTINUABLE) raise_code(STATUS_NONCONTINUABLE_EXCEPTION, rec);
			return TRUE;
		case ExceptionContinueSearch: break;
		case ExceptionNestedException:
			rec->ExceptionFlags |= EH_NESTED;
			if (d > nested) nested = d;
			break;
		default: raise_code(STATUS_INVALID_DISPOSITION, rec);
		}
	}
	return FALSE;
}

PVOID NTAPI unwind32(reg_t *target, PVOID ip, EXCEPTION_RECORD *rec, PVOID value)
{
	CONTEXT c;
	EXCEPTION_RECORD own = { .ExceptionCode = STATUS_UNWIND, .ExceptionAddress = __builtin_return_address(0) };
	PTEB t = rx_teb();
	(void)ip;
	RtlCaptureContext(&c);
	if (!rec) rec = &own;
	rec->ExceptionFlags |= EH_UNWINDING | (target ? 0 : EH_EXIT_UNWIND);
	while (t->NtTib.ExceptionList != LAST && t->NtTib.ExceptionList != target) {
		reg_t *f = t->NtTib.ExceptionList, *d;
		if (!good_frame(f) || (target && f > target)) raise_code(good_frame(f) ? STATUS_INVALID_UNWIND_TARGET : STATUS_BAD_STACK, rec);
		int r = call_handler32(rec, f, &c, &d, f->Handler, collided_handler32);
		if (r == ExceptionCollidedUnwind) f = d;
		else if (r != ExceptionContinueSearch) raise_code(STATUS_INVALID_DISPOSITION, rec);
		t->NtTib.ExceptionList = f->Next;
	}
	return value;
}

/* from RtlRaiseException in entry32.S, which has the registers of its caller in *c */
void raise_from(EXCEPTION_RECORD *rec, CONTEXT *c)
{
	rec->ExceptionAddress = (void *)c->Eip;
	if (RtlDispatchException(rec, c)) NtContinue(c, FALSE);
	NtRaiseException(rec, c, FALSE);
}

/* by the chain of ebp: code without frame pointers is passed over */
EXPORT USHORT NTAPI RtlCaptureStackBackTrace(DWORD skip, DWORD max, PVOID *out, PDWORD hash)
{
	ULONG n = 0, h = 0, *bp = __builtin_frame_address(0);
	for (ULONG i = 0; n < max && good_frame((reg_t *)bp) && bp[1]; i++) {
		if (i >= skip) { out[n++] = (void *)bp[1]; h += bp[1]; }
		if ((ULONG *)bp[0] <= bp) break;
		bp = (ULONG *)bp[0];
	}
	if (hash) *hash = h;
	return n;
}

EXPORT PVOID NTAPI RtlPcToFileHeader(PVOID pc, PVOID *base)
{
	struct module *m = module_of(pc);
	return *base = m ? m->e.DllBase : NULL;
}
