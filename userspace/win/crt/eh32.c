/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * eh32.c: the frames of exceptions of Visual C++ in 32-bit programs. A function
 * with try has a registration on its stack, linked at fs:[0]: the one before
 * it, its handler, and a number that says how far the function has come. The
 * compiler keeps that number up to date, so nothing follows from addresses.
 * Catch blocks, destructors, filters and __finally blocks are called with the
 * ebp of the function (glue32.S); a catch block returns where to go on.
 */
#include "crt.h"
#include "eh.h"

#define UNWINDS (EXCEPTION_UNWINDING | EXCEPTION_EXIT_UNWIND)
#define NOWHERE (-1)

/* ebp is behind it, the stack pointer of the function in front of it */
struct cxx_frame { struct cxx_frame *next; void *handler; int state; };
#define EBP(f) ((void *)((f) + 1))
#define ESP(f) (((void **)(f))[-1])

typedef EXCEPTION_DISPOSITION (__cdecl *handler_fn)(EXCEPTION_RECORD *, void *, CONTEXT *, void *);
int frame_call(void *code, void *ebp, handler_fn, void *data);                  /* data: third word of the registration the handler gets */
void frame_go(void *to, void *ebp, void *frame, void *esp) DECLSPEC_NORETURN;   /* also makes this frame the first of the list */
void frame_go_seh(void *to, void *ebp) DECLSPEC_NORETURN;

/* ---- C++ ---------------------------------------------------------------------------------------------- */

/* around a destructor: nothing may come out of it */
static EXCEPTION_DISPOSITION __cdecl no_exception(EXCEPTION_RECORD *r, void *frame, CONTEXT *c, void *d)
{
	(void)frame; (void)c; (void)d;
	if (!(r->ExceptionFlags & UNWINDS) && is_cxx(r)) terminate();
	return ExceptionContinueSearch;
}

static void destruct(struct cxx_frame *f, const struct func_info *i, int to)
{
	const struct unwind *u = (const void *)i->unwinds;
	struct ptd *t = ptd();
	while (f->state != to && f->state >= 0 && f->state < i->states) {
		int action = u[f->state].action;
		f->state = u[f->state].to;
		if (!action) continue;
		t->uncaught++;
		frame_call((void *)action, EBP(f), no_exception, NULL);
		t->uncaught--;
	}
}

/*
 * A catch block that runs. It is a function of its own on the same frame: a try
 * inside it belongs to the registration of frame_call(), not to that of the
 * frame, and its stack pointer stands meanwhile where that of the function was.
 */
struct running {
	struct active a;
	struct cxx_frame *f;
	const struct func_info *info;
	const struct try_block *of;
	void *esp;                      /* of the function */
};
static void end_catch(struct running *k, BOOL thrown)
{
	ESP(k->f) = k->esp;
	leave(&k->a, thrown);
}

static EXCEPTION_DISPOSITION __cdecl out_of_catch(EXCEPTION_RECORD *, void *, CONTEXT *, void *);

/* `where`: the registration the try block belongs to */
static DECLSPEC_NORETURN void catch_it(void *where, struct cxx_frame *f, const struct func_info *i, const struct try_block *b, const struct catcher *h, EXCEPTION_RECORD *r, CONTEXT *c)
{
	struct running run = { .f = f, .info = i, .of = b };
	RtlUnwind(where, NULL, r, NULL);
	r->ExceptionFlags &= ~(DWORD)UNWINDS;           /* `throw;` may send it on its way again */
	destruct(f, i, b->low);
	f->state = b->high + 1;
	run.esp = ESP(f);
	enter(&run.a, r, c);
	void *to = (void *)frame_call((void *)h->code, EBP(f), out_of_catch, &run);
	end_catch(&run, FALSE);
	frame_go(to, EBP(f), where, run.esp);
}

/* the try blocks from state `low` to `high` that the function is in */
static void search(void *where, struct cxx_frame *f, const struct func_info *i, int low, int high, EXCEPTION_RECORD *r, CONTEXT *c)
{
	BOOL cxx = is_cxx(r);
	const struct try_block *b = (const void *)i->tries;
	for (ULONG k = 0; k < i->ntry; k++, b++) {
		if (f->state < b->low || f->state > b->high || b->low < low || b->high > high) continue;
		const struct catcher *h = (const void *)b->catchers;
		for (int j = 0; j < b->n; j++, h++) {
			const struct catchable *with = NULL;
			if (cxx ? !takes(NULL, h, r, &with) : h->type && ((const struct type *)h->type)->name[0] && !(h->adj & ADJ_ANY)) continue;
			if (with && h->object) build(NULL, (char *)EBP(f) + h->object, h->adj & ADJ_REFERENCE, object_of(r), with);
			catch_it(where, f, i, b, h, r, c);
		}
	}
}
/* is it for the catch blocks of such a function? A translator may make a C++ exception of it first */
static BOOL wanted(const struct func_info *i, EXCEPTION_RECORD *r, CONTEXT *c)
{
	struct ptd *t = ptd();
	if (!i->ntry) return FALSE;
	if (is_cxx(r)) return TRUE;
	if (i->magic >= CXX_MAGIC + 2 && i->flags & FI_CXX_ONLY) return FALSE;
	if (t->translator && r->ExceptionCode != (DWORD)STATUS_BREAKPOINT) {
		EXCEPTION_POINTERS e = { r, c };
		t->translator(r->ExceptionCode, &e);    /* throws, if it knows the code */
	}
	return TRUE;
}

/* around a catch block: what leaves it ends the life of its variables and of the object it handled, unless that is what leaves */
static EXCEPTION_DISPOSITION __cdecl out_of_catch(EXCEPTION_RECORD *r, void *frame, CONTEXT *c, void *d)
{
	struct running *k = ((struct running **)frame)[2];
	(void)d;
	if (r->ExceptionFlags & UNWINDS) {
		destruct(k->f, k->info, k->of->high + 1);
		end_catch(k, TRUE);
		return ExceptionContinueSearch;
	}
	if (wanted(k->info, r, c)) search(frame, k->f, k->info, k->of->high + 1, k->of->catch_high, r, c);
	k->a.passing = object_of(r);
	return ExceptionContinueSearch;
}

/* glue32.S: every function has a few bytes of its own as handler, which put its table into eax and come here */
int cxx_frame_handler(const struct func_info *i, EXCEPTION_RECORD *r, struct cxx_frame *f, CONTEXT *c)
{
	if (r->ExceptionFlags & UNWINDS) { destruct(f, i, NOWHERE); return ExceptionContinueSearch; }
	if (wanted(i, r, c)) search(f, f, i, 0, i->states, r, c);
	if (is_cxx(r) && i->magic >= CXX_MAGIC + 2 && i->flags & FI_NOEXCEPT) terminate();
	return ExceptionContinueSearch;
}

/* ---- __try --------------------------------------------------------------------------------------------- */

struct scope { int outer; void *filter, *handler; };                            /* no filter: a __finally block */
struct seh_frame { struct seh_frame *next; void *handler; const struct scope *scopes; int level; };

static EXCEPTION_DISPOSITION __cdecl out_of_finally(EXCEPTION_RECORD *r, void *frame, CONTEXT *c, void *d)
{
	(void)r; (void)frame; (void)c; (void)d;
	return ExceptionContinueSearch;                 /* its frame has left the block already: `level` */
}

EXPORT void __cdecl _local_unwind2(struct seh_frame *f, int to)
{
	while (f->level != NOWHERE && (to == NOWHERE || f->level > to)) {
		const struct scope *s = &f->scopes[f->level];
		f->level = s->outer;
		if (!s->filter) frame_call(s->handler, EBP(f), out_of_finally, NULL);
	}
}
EXPORT void __cdecl _global_unwind2(void *f) { RtlUnwind(f, NULL, NULL, NULL); }

EXPORT int __cdecl _except_handler3(EXCEPTION_RECORD *r, struct seh_frame *f, CONTEXT *c, void *d)
{
	EXCEPTION_POINTERS p = { r, c }, *seen = &p;
	(void)d;
	__asm__("" : "+r"(seen));                       /* filters read it while this function runs, and only then */
	if (r->ExceptionFlags & UNWINDS) { _local_unwind2(f, NOWHERE); return ExceptionContinueSearch; }
	((EXCEPTION_POINTERS **)f)[-1] = seen;          /* GetExceptionInformation() reads it there */
	for (int l = f->level; l != NOWHERE; l = f->scopes[l].outer) {
		const struct scope *s = &f->scopes[l];
		if (!s->filter) continue;
		int v = frame_call(s->filter, EBP(f), out_of_finally, NULL);
		if (v < 0) return ExceptionContinueExecution;
		if (!v) continue;
		RtlUnwind(f, NULL, r, NULL);
		_local_unwind2(f, l);
		f->level = s->outer;
		frame_go_seh(s->handler, EBP(f));       /* it takes its stack pointer from the frame itself */
	}
	return ExceptionContinueSearch;
}

/* The same with /GS: the address of the table is hidden by the module's cookie, the table
 * says where in the frame two more cookies lie, and -2 is outside of every block. */
#define NOWHERE4 (-2)
struct scopes4 { int gs, gs_xor, eh, eh_xor; struct scope s[]; };
typedef void (__fastcall *cookie_fn)(ULONG_PTR);

static const struct scopes4 *table4(const struct seh_frame *f, const ULONG *cookie) { return (const void *)((ULONG_PTR)f->scopes ^ *cookie); }
static void check4(const struct seh_frame *f, const struct scopes4 *t, cookie_fn check)
{
	char *ebp = (char *)EBP(f);
	if (t->gs != NOWHERE4) check((ULONG_PTR)(ebp + t->gs_xor) ^ *(ULONG_PTR *)(ebp + t->gs));
	check((ULONG_PTR)(ebp + t->eh_xor) ^ *(ULONG_PTR *)(ebp + t->eh));
}

EXPORT void __cdecl _local_unwind4(ULONG *cookie, struct seh_frame *f, int to)
{
	const struct scopes4 *t = table4(f, cookie);
	while (f->level != NOWHERE4 && (to == NOWHERE4 || f->level > to)) {
		const struct scope *s = &t->s[f->level];
		f->level = s->outer;
		if (!s->filter) frame_call(s->handler, EBP(f), out_of_finally, NULL);
	}
}

EXPORT int __cdecl _except_handler4_common(ULONG *cookie, cookie_fn check, EXCEPTION_RECORD *r, struct seh_frame *f, CONTEXT *c, void *d)
{
	EXCEPTION_POINTERS p = { r, c }, *seen = &p;
	const struct scopes4 *t = table4(f, cookie);
	(void)d;
	__asm__("" : "+r"(seen));
	check4(f, t, check);
	if (r->ExceptionFlags & UNWINDS) { _local_unwind4(cookie, f, NOWHERE4); return ExceptionContinueSearch; }
	((EXCEPTION_POINTERS **)f)[-1] = seen;
	for (int l = f->level; l != NOWHERE4; l = t->s[l].outer) {
		const struct scope *s = &t->s[l];
		if (!s->filter) continue;
		int v = frame_call(s->filter, EBP(f), out_of_finally, NULL);
		if (v < 0) return ExceptionContinueExecution;
		if (!v) continue;
		RtlUnwind(f, NULL, r, NULL);
		_local_unwind4(cookie, f, l);
		f->level = s->outer;
		check4(f, t, check);
		frame_go_seh(s->handler, EBP(f));
	}
	return ExceptionContinueSearch;
}

/* ---- longjmp ------------------------------------------------------------------------------------------- */

/* buffer of _setjmp3: registers, registration, level, 'VC20', what to call, its data */
struct jump { ULONG reg[6]; void *frame; int level; ULONG cookie; void (__stdcall *unwind)(struct jump *); ULONG data[6]; };
#define HAS_UNWIND 0x56433230

EXPORT void __stdcall __CxxLongjmpUnwind(struct jump *b) { destruct(b->frame, (const void *)b->data[0], b->level); }
EXPORT void __stdcall _seh_longjmp_unwind(struct jump *b) { _local_unwind2(b->frame, b->level); }

/* what the compiler gives to _setjmp3 */
void jump_note(struct jump *b, int n, ULONG *more)
{
	b->cookie = HAS_UNWIND;
	b->unwind = n > 0 ? (void *)more[0] : NULL;
	b->level = n > 1 ? (int)more[1] : b->frame == (void *)-1 ? NOWHERE : ((struct seh_frame *)b->frame)->level;
	for (int i = 2; i < n && i < 8; i++) b->data[i - 2] = more[i];
}
/* the frames in between go, then what the function itself has begun since setjmp */
void jump_unwind(struct jump *b)
{
	if (b->frame != rx_teb()->NtTib.ExceptionList) RtlUnwind(b->frame, NULL, NULL, NULL);
	if (b->cookie == HAS_UNWIND && b->unwind) b->unwind(b);
}
