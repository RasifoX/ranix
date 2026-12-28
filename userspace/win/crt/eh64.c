/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * eh64.c: the frames of C++ exceptions of Visual C++ on x64 (frame handler 3).
 *
 * The compiler cuts a function with try into pieces: the function itself and
 * one funclet for every catch block and every destructor to run while
 * unwinding. All pieces share one FuncInfo and one frame. A state number says
 * how far the function has come: which try blocks it is in and which objects
 * are alive. Normally the state follows from the instruction pointer; while a
 * catch block runs, the frame of the piece around it still stands at the old
 * call, so its state is the one of the try block that was left. For that, the
 * "unwind help" slot the compiler reserves in the frame points to a chain of
 * the catch blocks running in this function.
 */
#include "crt.h"
#include "eh.h"

#define SLOT_EMPTY ((struct active *)-2)        /* what the compiler stores at the start of the function */

/* a visit to one frame */
struct piece {
	char *base, *frame;             /* image, frame of the function */
	const struct func_info *f;
	const struct try_block *tries;
	int self;                       /* the catch block of this try block; -1 = the function itself */
	struct active **slot, *running;
	int state;
};

/* what phase one hands to the catch block at the end of phase two */
struct call {
	char *frame, *code;
	struct active **slot;
	int block, state;
	EXCEPTION_RECORD *rec;
	CONTEXT *ctx;
};

void *funclet_call(void *code, void *frame, struct active *);

static int state_of(const struct piece *p, ULONG64 ip)
{
	const struct ip_state *s = (const void *)(p->base + p->f->ips);
	ULONG rva = (ULONG)(ip - (ULONG64)p->base), lo = 0, hi = p->f->nips;
	while (lo < hi) { ULONG m = (lo + hi) / 2; if (s[m].ip <= rva) lo = m + 1; else hi = m; }
	return lo ? s[lo - 1].state : -1;
}

/* the catch block a try block or a state lies in: the innermost one, -1 = none */
static int owner_of(const struct piece *p, int state)
{
	int in = -1;                            /* with catch blocks inside catch blocks, several match: the highest is the innermost */
	for (ULONG i = 0; i < p->f->ntry; i++)
		if (state > p->tries[i].high && state <= p->tries[i].catch_high && (in < 0 || p->tries[i].high > p->tries[in].high)) in = (int)i;
	return in;
}

static void look(struct piece *p, void *frame, DISPATCHER_CONTEXT *d)
{
	p->base = (char *)d->ImageBase;
	p->f = (const void *)(p->base + *(int *)d->HandlerData);
	p->tries = (const void *)(p->base + p->f->tries);
	p->frame = frame;
	p->self = -1;
	p->slot = NULL;
	p->running = NULL;
	p->state = state_of(p, d->ControlPc);
	if (!p->f->ntry) return;
	const RUNTIME_FUNCTION *f = d->FunctionEntry;
	for (;;) {                              /* a part of a function split up by the optimizer: go to its start */
		const BYTE *u = (const BYTE *)p->base + f->UnwindData;
		if (!(u[0] >> 3 & UNW_FLAG_CHAININFO)) break;
		f = (const void *)(u + 4 + ((u[2] + 1) & ~1) * 2);
	}
	for (ULONG i = 0; i < p->f->ntry && p->self < 0; i++) {
		const struct catcher *c = (const void *)(p->base + p->tries[i].catchers);
		for (int k = 0; k < p->tries[i].n; k++, c++) if ((DWORD)c->code == f->BeginAddress) {
			p->self = (int)i;
			p->frame = *(char **)((char *)frame + c->frame);
			break;
		}
	}
	p->slot = (struct active **)(p->frame + p->f->help);
	struct active *a = *p->slot;
	while (a != SLOT_EMPTY && a && owner_of(p, p->tries[a->block].low) != p->self) a = a->outer;
	if (a != SLOT_EMPTY && a) { p->running = a; p->state = p->tries[a->block].low; }
}

/* destructors, from the state the frame is in to `to` or, in a catch block, to its start */
static void unwind(struct piece *p, int to)
{
	const struct unwind *u = (const void *)(p->base + p->f->unwinds);
	int floor = p->self >= 0 ? p->tries[p->self].high : -1;
	struct ptd *t = ptd();
	for (int s = p->state; s != to && s > floor && s < p->f->states; ) {
		int action = u[s].action;
		s = u[s].to;
		if (!action) continue;
		t->uncaught++;
		funclet_call(p->base + action, p->frame, NULL);
		t->uncaught--;
	}
}

/* language handler of funclet_call. A destructor may not let an exception out; a catch block may */
int funclet_handler(EXCEPTION_RECORD *r, char *frame, CONTEXT *c, DISPATCHER_CONTEXT *d)
{
	struct active *a = *(struct active **)(frame + 0x20);
	(void)c; (void)d;
	if (!(r->ExceptionFlags & (EXCEPTION_UNWINDING | EXCEPTION_EXIT_UNWIND))) {
		if (a) a->passing = object_of(r);
		else if (is_cxx(r)) terminate();
	} else if (a) leave(a, TRUE);
	return ExceptionContinueSearch;
}

/* called by the unwinder on top of the stack of the throw, which is still there; returns where to go on */
static void *run_catch(EXCEPTION_RECORD *u)
{
	const struct call *c = (const void *)u->ExceptionInformation[1];
	struct active a = { .outer = *c->slot, .slot = c->slot, .block = c->block };
	*c->slot = &a;
	enter(&a, c->rec, c->ctx);
	void *to = funclet_call(c->code, c->frame, &a);
	leave(&a, FALSE);
	return to;
}

EXPORT int __cdecl __CxxFrameHandler3(EXCEPTION_RECORD *r, void *frame, CONTEXT *ctx, DISPATCHER_CONTEXT *d)
{
	struct piece p;
	struct ptd *t;
	look(&p, frame, d);
	if (r->ExceptionFlags & (EXCEPTION_UNWINDING | EXCEPTION_EXIT_UNWIND)) {
		int to = -1;
		if (r->ExceptionFlags & EXCEPTION_TARGET_UNWIND) {
			if (r->ExceptionCode == (DWORD)STATUS_UNWIND_CONSOLIDATE && r->ExceptionInformation[0] == (ULONG_PTR)run_catch)
				to = ((const struct call *)r->ExceptionInformation[1])->state;
			else if (r->ExceptionCode == (DWORD)STATUS_LONGJUMP) to = state_of(&p, d->TargetIp);
		}
		if (p.f->states) unwind(&p, to);
		if (p.running && p.running->left) *p.slot = p.running->outer;
		return ExceptionContinueSearch;
	}
	BOOL cxx = is_cxx(r), any = cxx || p.f->magic < CXX_MAGIC + 2 || !(p.f->flags & FI_CXX_ONLY);
	if (p.f->ntry && any) {
		if (!cxx && (t = ptd())->translator && r->ExceptionCode != (DWORD)STATUS_BREAKPOINT) {
			EXCEPTION_POINTERS e = { r, ctx };
			t->translator(r->ExceptionCode, &e);    /* throws, if it knows the code */
		}
		for (ULONG i = p.running ? p.running->block + 1 : 0; i < p.f->ntry; i++) {
			const struct try_block *b = &p.tries[i];
			const struct catchable *with = NULL;
			if (p.state < b->low || p.state > b->high || owner_of(&p, b->low) != p.self) continue;
			const struct catcher *h = (const void *)(p.base + b->catchers);
			for (int k = 0; k < b->n; k++, h++) {
				if (cxx ? !takes(p.base, h, r, &with) : h->type && ((const struct type *)(p.base + h->type))->name[0] && !(h->adj & ADJ_ANY)) continue;
				if (with && h->object) build((char *)r->ExceptionInformation[3], p.frame + h->object, h->adj & ADJ_REFERENCE, (void *)r->ExceptionInformation[1], with);
				struct call c = { p.frame, p.base + h->code, p.slot, (int)i, b->low, r, ctx };
				EXCEPTION_RECORD u = { .ExceptionCode = STATUS_UNWIND_CONSOLIDATE, .ExceptionFlags = EXCEPTION_NONCONTINUABLE, .NumberParameters = 2,
					.ExceptionInformation = { (ULONG_PTR)run_catch, (ULONG_PTR)&c } };
				CONTEXT to;
				RtlUnwindEx(frame, c.code, &u, NULL, &to, d->HistoryTable);
				__builtin_unreachable();
			}
		}
	}
	if (cxx && p.f->magic >= CXX_MAGIC + 2 && p.f->flags & FI_NOEXCEPT) terminate();
	return ExceptionContinueSearch;
}
