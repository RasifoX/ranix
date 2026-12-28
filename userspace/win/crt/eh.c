/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * eh.c: C++ exceptions of Visual C++: which catch block takes what, the life of
 * the object thrown, type information, dynamic_cast. The frames are in eh64.c
 * and eh32.c.
 */
#include "crt.h"
#include "eh.h"

BOOL is_cxx(const EXCEPTION_RECORD *r)
{
	return r->ExceptionCode == CXX_CODE && r->NumberParameters >= NPARAMS && r->ExceptionInformation[0] >= CXX_MAGIC && r->ExceptionInformation[0] <= CXX_MAGIC + 2;
}
void *object_of(const EXCEPTION_RECORD *r) { return is_cxx(r) ? (void *)r->ExceptionInformation[1] : NULL; }

static void *moved(void *p, const struct move *m)
{
	char *q = (char *)p + m->member;
	if (m->vbtable >= 0) q = (char *)p + m->member + m->vbtable + *(int *)(*(char **)((char *)p + m->vbtable) + m->vindex);
	return q;
}

static void destroy(EXCEPTION_RECORD *r)
{
	if (!is_cxx(r)) return;
	const struct throw_info *t = (const void *)r->ExceptionInformation[2];
	if (t && t->destroy && r->ExceptionInformation[1]) ((void (THISCALL *)(void *))(IMAGE_OF(r) + t->destroy))((void *)r->ExceptionInformation[1]);
}

/* a catch block begins */
void enter(struct active *a, EXCEPTION_RECORD *r, CONTEXT *c)
{
	struct ptd *t = ptd();
	a->prev = t->frames;
	a->rec = r;
	a->old_rec = t->exc;
	a->old_ctx = t->ctx;
	a->object = object_of(r);
	t->frames = a;
	t->exc = r;
	t->ctx = c;
}

/*
 * The catch block is over, by its end or by an exception. In the second case
 * the record stays in the frame until that is unwound as well: it says that
 * the objects of the try block are gone already.
 */
void leave(struct active *a, BOOL thrown)
{
	struct ptd *t = ptd();
	BOOL used = a->object && a->passing == a->object;       /* `throw;`: the object lives on */
	for (struct active *b = a->prev; b && !used; b = b->prev) used = a->object && b->object == a->object;
	t->frames = a->prev;
	t->exc = a->old_rec;
	t->ctx = a->old_ctx;
	if (thrown) a->left = TRUE; else if (a->slot) *a->slot = a->outer;
	if (!used) destroy(a->rec);
}

/* does this catch take this type? *with gets how to convert */
BOOL takes(char *image, const struct catcher *h, const EXCEPTION_RECORD *r, const struct catchable **with)
{
	const struct type *want = h->type ? (const void *)(image + h->type) : NULL;
	*with = NULL;
	if (!want || !want->name[0] || h->adj & ADJ_ANY) return TRUE;
	const struct throw_info *t = (const void *)r->ExceptionInformation[2];
	const char *base = IMAGE_OF(r);
	if (!t || !t->types || (t->attr & ADJ_CV & ~h->adj)) return FALSE;
	const struct catchables *l = (const void *)(base + t->types);
	for (int i = 0; i < l->n; i++) {
		const struct catchable *c = (const void *)(base + l->at[i]);
		const struct type *have = (const void *)(base + c->type);
		if ((have != want && strcmp(have->name, want->name)) || (c->props & CT_REFERENCE_ONLY && !(h->adj & ADJ_REFERENCE))) continue;
		*with = c;
		return TRUE;
	}
	return FALSE;
}

void build(char *base, void *to, BOOL reference, void *object, const struct catchable *c)
{
	if (reference) *(void **)to = moved(object, &c->to);
	else if (c->props & CT_SIMPLE) {
		memmove(to, object, c->size);
		if (c->size == sizeof(void *) && *(void **)to) *(void **)to = moved(*(void **)to, &c->to);      /* a pointer: to its base */
	} else if (!c->copy) memmove(to, moved(object, &c->to), c->size);
	else if (c->props & CT_VIRTUAL_BASE) ((void (THISCALL *)(void *, void *, int))(base + c->copy))(to, moved(object, &c->to), 1);
	else ((void (THISCALL *)(void *, void *))(base + c->copy))(to, moved(object, &c->to));
}

/* ---- throw ---------------------------------------------------------------------------------------------------- */

EXPORT DECLSPEC_NORETURN void WINAPI _CxxThrowException(void *object, const struct throw_info *info)
{
	if (!object && !info) {                 /* throw; */
		const EXCEPTION_RECORD *r = ptd()->exc;
		if (!r) terminate();
		RaiseException(r->ExceptionCode, r->ExceptionFlags & EXCEPTION_NONCONTINUABLE, r->NumberParameters, r->ExceptionInformation);
	}
	ULONG_PTR a[NPARAMS] = { CXX_MAGIC, (ULONG_PTR)object, (ULONG_PTR)info };
#ifdef _WIN64
	RtlPcToFileHeader((void *)info, (void **)&a[3]);
#endif
	RaiseException(CXX_CODE, EXCEPTION_NONCONTINUABLE, NPARAMS, a);
	terminate();
}

static void call_end(vfn f)
{
	if (f) f();
	abort();
}
EXPORT DECLSPEC_NORETURN void __cdecl terminate(void) { call_end(ptd()->terminate); __builtin_unreachable(); }
EXPORT DECLSPEC_NORETURN void __cdecl unexpected(void) { if (ptd()->unexpected) ptd()->unexpected(); terminate(); }
EXPORT vfn __cdecl set_terminate(vfn f) { vfn o = ptd()->terminate; ptd()->terminate = f; return o ? o : (vfn)abort; }
EXPORT vfn __cdecl set_unexpected(vfn f) { vfn o = ptd()->unexpected; ptd()->unexpected = f; return o ? o : (vfn)terminate; }
EXPORT vfn __cdecl _get_terminate(void) { vfn o = ptd()->terminate; return o ? o : (vfn)abort; }
EXPORT vfn __cdecl _get_unexpected(void) { vfn o = ptd()->unexpected; return o ? o : (vfn)terminate; }
typedef void (__cdecl *translator)(unsigned, EXCEPTION_POINTERS *);
EXPORT translator __cdecl _set_se_translator(translator f) { translator o = ptd()->translator; ptd()->translator = f; return o; }

EXPORT BOOL __cdecl __uncaught_exception(void) { return ptd()->uncaught != 0; }
EXPORT int __cdecl __uncaught_exceptions(void) { return ptd()->uncaught; }
EXPORT int *__cdecl __processing_throw(void) { return &ptd()->uncaught; }
EXPORT void *__cdecl __current_exception(void) { return &ptd()->exc; }
EXPORT void *__cdecl __current_exception_context(void) { return &ptd()->ctx; }

/* for __except filters in C++ code and for the C++ library */
EXPORT void __cdecl __DestructExceptionObject(EXCEPTION_RECORD *r) { if (r) destroy(r); }
EXPORT void *__cdecl __AdjustPointer(void *p, const struct move *m) { return moved(p, m); }
EXPORT int __cdecl __FrameUnwindFilter(EXCEPTION_POINTERS *e) { if (is_cxx(e->ExceptionRecord)) terminate(); return EXCEPTION_CONTINUE_SEARCH; }
EXPORT int __cdecl __CxxExceptionFilter(EXCEPTION_POINTERS *e, const struct type *want, int adj, void *to)
{
	if (!e || !is_cxx(e->ExceptionRecord)) return EXCEPTION_CONTINUE_SEARCH;
	const EXCEPTION_RECORD *r = e->ExceptionRecord;
	const struct catchable *with;
	/* the type is given as an address, takes() wants what the tables have: search by name here */
	if (want && want->name[0]) {
		const struct throw_info *t = (const void *)r->ExceptionInformation[2];
		const char *base = IMAGE_OF(r);
		if (!t || !t->types) return EXCEPTION_CONTINUE_SEARCH;
		const struct catchables *l = (const void *)(base + t->types);
		with = NULL;
		for (int i = 0; i < l->n && !with; i++) {
			const struct catchable *c = (const void *)(base + l->at[i]);
			if (!strcmp(((const struct type *)(base + c->type))->name, want->name) && (!(c->props & CT_REFERENCE_ONLY) || adj & ADJ_REFERENCE)) with = c;
		}
		if (!with) return EXCEPTION_CONTINUE_SEARCH;
		if (to) build((char *)base, to, adj & ADJ_REFERENCE, (void *)r->ExceptionInformation[1], with);
	}
	return EXCEPTION_EXECUTE_HANDLER;
}
EXPORT int __cdecl __CxxQueryExceptionSize(void) { return sizeof(struct active); }
EXPORT int __cdecl __CxxRegisterExceptionObject(EXCEPTION_POINTERS *e, struct active *a)
{
	struct ptd *t = ptd();
	static struct active *nowhere;
	*a = (struct active){ .prev = t->frames, .slot = &nowhere, .rec = e ? e->ExceptionRecord : NULL, .old_rec = t->exc, .old_ctx = t->ctx };
	a->object = a->rec ? object_of(a->rec) : NULL;
	t->frames = a;
	if (e) { t->exc = e->ExceptionRecord; t->ctx = e->ContextRecord; }
	return 1;
}
EXPORT int __cdecl __CxxDetectRethrow(EXCEPTION_POINTERS *e) { return e && ptd()->exc && object_of(e->ExceptionRecord) && object_of(e->ExceptionRecord) == object_of(ptd()->exc); }
EXPORT void __cdecl __CxxUnregisterExceptionObject(struct active *a, int rethrown) { if (rethrown) a->passing = a->object; leave(a, FALSE); }
EXPORT BOOL __cdecl _IsExceptionObjectToBeDestroyed(void *object)
{
	for (struct active *a = ptd()->frames; a; a = a->prev) if (a->object == object) return FALSE;
	return TRUE;
}

/* ---- run-time type information ----------------------------------------------------------------------------------- */

struct base { int type; ULONG inner; struct move to; ULONG attr; int tree; };
#define BASE_NOT_PUBLIC (1 | 8)         /* not visible, or private in the whole object */
struct tree { ULONG sig, attr, n; int bases; };
struct locator {
	ULONG sig, offset, cd;
	int type, tree;
#ifdef _WIN64
	int self;
#endif
};

static const struct locator *locate(void *p, char **base)
{
	const struct locator *l = (*(const struct locator ***)p)[-1];
#ifdef _WIN64
	if (l->sig) *base = (char *)l - l->self;
	else RtlPcToFileHeader((void *)l, (void **)base);
#else
	*base = NULL;
#endif
	return l;
}
static char *whole(void *p, const struct locator *l) { return (char *)p - l->offset - (l->cd ? *(int *)((char *)p - l->cd) : 0); }

EXPORT void *__cdecl __RTCastToVoid(void *p) { char *base; return p ? whole(p, locate(p, &base)) : NULL; }

static DECLSPEC_NORETURN void throw_bad(int kind, const char *text);
enum { BAD_CAST, BAD_TYPEID, NON_RTTI };

EXPORT const struct type *__cdecl __RTtypeid(void *p)
{
	char *base;
	if (!p) throw_bad(BAD_TYPEID, "Attempted a typeid of nullptr pointer!");
	const struct locator *l = locate(p, &base);
	return (const void *)(base + l->type);
}

static BOOL same(const struct type *a, const struct type *b) { return a == b || !strcmp(a->name, b->name); }

EXPORT void *__cdecl __RTDynamicCast(void *p, int offset, const struct type *from, const struct type *to, int reference)
{
	char *base, *found = NULL;
	if (!p) return NULL;
	const struct locator *l = locate(p, &base);
	char *all = whole(p, l), *part = (char *)p - offset;
	const struct tree *t = (const void *)(base + l->tree);
	const int *list = (const void *)(base + t->bases);
	#define BASE(i) ((const struct base *)(base + list[i]))
	#define TYPE(b) ((const struct type *)(base + (b)->type))
	BOOL visible = FALSE, twice = FALSE;
	char *across = NULL;
	/* every base comes right in front of its own bases. First choice: a target that contains the part we have */
	for (ULONG i = 0; i < t->n && !found; i++) {
		const struct base *b = BASE(i);
		if (!same(TYPE(b), to)) continue;
		char *at = moved(all, &b->to);
		for (ULONG k = i; k <= i + b->inner && k < t->n; k++) {
			const struct base *s = BASE(k);
			if (same(TYPE(s), from) && moved(all, &s->to) == part && !(s->attr & BASE_NOT_PUBLIC && !(b->attr & BASE_NOT_PUBLIC))) { found = at; break; }
		}
		if (b->attr & BASE_NOT_PUBLIC) continue;
		if (across && across != at) twice = TRUE;
		across = at;
	}
	/* second: a public base of the whole object, if there is only one and our part is public as well */
	if (!found && across && !twice) {
		for (ULONG i = 0; i < t->n && !visible; i++) { const struct base *s = BASE(i); visible = same(TYPE(s), from) && moved(all, &s->to) == part && !(s->attr & BASE_NOT_PUBLIC); }
		if (visible) found = across;
	}
	if (!found && reference) throw_bad(BAD_CAST, "Bad dynamic_cast!");
	return found;
}

/* ".?AVfoo@@" for people: __unDName does it, without the "class " in front */
EXPORT char *__cdecl __unDName(char *out, const char *name, int max, void *(__cdecl *get)(SIZE_T), void (__cdecl *put)(void *), USHORT flags);

struct type_text { struct type_text *next; char text[]; };
static struct type_text *g_texts;

EXPORT const char *__cdecl __std_type_info_name(struct type *t_data, void *list)
{
	/* the callers pass the part behind the vtable pointer */
	char **cache = (char **)t_data;
	const char *raw = (const char *)(cache + 1);
	(void)list;
	if (*cache) return *cache;
	char *s = __unDName(NULL, raw + 1, 0, malloc, free, 0x2800);
	if (!s) return NULL;
	SIZE_T n = strlen(s);
	while (n && s[n - 1] == ' ') s[--n] = 0;
	if (InterlockedCompareExchangePointer((void **)cache, s, NULL)) free(s);
	return *cache;
}
EXPORT int __cdecl __std_type_info_compare(const char **a, const char **b) { return a == b ? 0 : strcmp((const char *)(a + 1) + 1, (const char *)(b + 1) + 1); }
EXPORT SIZE_T __cdecl __std_type_info_hash(const char **a)
{
	ULONG64 h = 14695981039346656037ull;
	for (const char *s = (const char *)(a + 1) + 1; *s; s++) h = (h ^ (BYTE)*s) * 1099511628211ull;
	return h ^ h >> 32;
}
EXPORT void __cdecl __std_type_info_destroy_list(void *list) { (void)list; (void)g_texts; }
EXPORT BOOL __cdecl _is_exception_typeof(const struct type *t, EXCEPTION_POINTERS *e) { return t && e && __CxxExceptionFilter(e, t, ADJ_REFERENCE, NULL) == EXCEPTION_EXECUTE_HANDLER; }
EXPORT int __cdecl __TypeMatch(const struct catcher *h, const struct catchable *c, const struct throw_info *t)
{
	/* both sides relative to the image of the exception that is being handled */
	const EXCEPTION_RECORD *r = ptd()->exc;
	char *base = r && is_cxx(r) ? IMAGE_OF(r) : NULL;
	if (!h->type || h->adj & ADJ_ANY) return 1;
	if (!r || !is_cxx(r)) return 0;
	const struct type *want = (const void *)(base + h->type), *have = (const void *)(base + c->type);
	return (want == have || !strcmp(want->name, have->name)) && !(c->props & CT_REFERENCE_ONLY && !(h->adj & ADJ_REFERENCE)) && !(t->attr & ADJ_CV & ~h->adj);
}

struct std_text { char *s; BOOLEAN own; };
EXPORT void __cdecl __std_exception_copy(const struct std_text *from, struct std_text *to)
{
	if (from->own && from->s) { to->s = cdup(from->s); to->own = to->s != NULL; }
	else { to->s = from->s; to->own = FALSE; }
}
EXPORT void __cdecl __std_exception_destroy(struct std_text *t) { if (t->own) free(t->s); t->s = NULL; t->own = FALSE; }

/* ---- the classes of the runtime: exception, bad_cast, bad_typeid, __non_rtti_object, type_info ------------------------ */

struct exception { const void *const *vft; struct std_text text; };
static void exception_set(struct exception *e, const void *const *vft, const char *s, BOOL copy)
{
	e->vft = vft;
	e->text.own = copy && s;
	e->text.s = e->text.own ? cdup(s) : (char *)s;
}
static const char *THISCALL exception_what(struct exception *e) { return e->text.s ? e->text.s : "Unknown exception"; }
static void THISCALL exception_end(struct exception *e) { __std_exception_destroy(&e->text); }
/* flags: 1 = free the memory as well, 2 = an array with its length in front */
static void *THISCALL exception_delete(struct exception *e, unsigned flags)
{
	if (flags & 2) {
		SIZE_T *n = (SIZE_T *)e - 1;
		for (SIZE_T i = *n; i--; ) exception_end(e + i);
		if (flags & 1) free(n);
		return n;
	}
	exception_end(e);
	if (flags & 1) free(e);
	return e;
}
static void *THISCALL type_delete(struct type *t, unsigned flags) { if (flags & 1) free(t); return t; }

/* tables like the ones the Microsoft compiler makes: offsets from the start of the image, filled in at the start */
#define TYPE_TEXT 32
struct own_type { const void *vft; char *spare; char name[TYPE_TEXT]; };
static const void *type_table[2];
#ifdef MSVCRT                                   /* the newer runtimes have them in std:: */
#define CLASS_NAME(c) { .name = ".?AV" c "@@" }
#else
#define CLASS_NAME(c) { .name = ".?AV" c "@std@@" }
#endif
static struct own_type own_types[5] = { CLASS_NAME("exception"), CLASS_NAME("bad_cast"), CLASS_NAME("bad_typeid"), CLASS_NAME("__non_rtti_object"), { .name = ".?AVtype_info@@" } };
static struct base own_bases[5];
static int own_lists[5][3];
static struct tree own_trees[5];
static struct locator own_locators[5];
static const void *own_tables[5][3];
static struct { int n, at[3]; } own_catch[4];
static struct catchable own_catchables[4];
static struct throw_info own_throws[4];
#ifdef _WIN64
extern char __ImageBase[];
#define RVA(p) ((int)((char *)(p) - __ImageBase))
#else
#define RVA(p) ((int)(p))
#endif

static void exception_copy(struct exception *to, const struct exception *from) { to->vft = from->vft; __std_exception_copy(&from->text, &to->text); }
#define COPY(i) static void THISCALL copy##i(struct exception *to, const struct exception *from) { exception_copy(to, from); to->vft = (const void *const *)&own_tables[i][1]; }
COPY(0) COPY(1) COPY(2) COPY(3)

void eh_init(void)
{
	static void (THISCALL *const copies[4])(struct exception *, const struct exception *) = { copy0, copy1, copy2, copy3 };
	static const BYTE parents[5][3] = { { 0 }, { 1, 0 }, { 2, 0 }, { 3, 2, 0 }, { 4 } }, count[5] = { 1, 2, 2, 3, 1 };
	for (int i = 0; i < 5; i++) {
		own_types[i].vft = &own_tables[4][1];
		own_bases[i] = (struct base){ RVA(&own_types[i]), count[i] - 1u, { 0, -1, 0 }, 0x40, RVA(&own_trees[i]) };
		for (int k = 0; k < count[i]; k++) own_lists[i][k] = RVA(&own_bases[parents[i][k]]);
		own_trees[i] = (struct tree){ 0, 0, count[i], RVA(own_lists[i]) };
		own_locators[i] = (struct locator){ .type = RVA(&own_types[i]), .tree = RVA(&own_trees[i]) };
#ifdef _WIN64
		own_locators[i].sig = 1;
		own_locators[i].self = RVA(&own_locators[i]);
#endif
		own_tables[i][0] = &own_locators[i];
		own_tables[i][1] = i == 4 ? (void *)type_delete : (void *)exception_delete;
		own_tables[i][2] = i == 4 ? NULL : (void *)exception_what;
		if (i == 4) continue;
		own_catchables[i] = (struct catchable){ 0, RVA(&own_types[i]), { 0, -1, 0 }, sizeof(struct exception), RVA(copies[i]) };
		own_catch[i].n = count[i];
		for (int k = 0; k < count[i]; k++) own_catch[i].at[k] = RVA(&own_catchables[parents[i][k]]);
		own_throws[i] = (struct throw_info){ 0, RVA(exception_end), 0, RVA(&own_catch[i]) };
	}
	type_table[0] = own_tables[4][1];
}

static DECLSPEC_NORETURN void throw_bad(int kind, const char *text)
{
	int i = kind == BAD_CAST ? 1 : kind == BAD_TYPEID ? 2 : 3;
	struct exception e;
	exception_set(&e, &own_tables[i][1], text, TRUE);
	_CxxThrowException(&e, &own_throws[i]);
}

#ifdef MSVCRT
/* members by their decorated names, see msvcrt.def: cxx_KIND_CLASS */
#define CLASS(name, i) \
	EXPORT struct exception *THISCALL cxx_text_##name(struct exception *e, const char *const *s) { exception_set(e, &own_tables[i][1], *s, TRUE); return e; } \
	EXPORT struct exception *THISCALL cxx_plain_##name(struct exception *e, const char *s) { exception_set(e, &own_tables[i][1], s, TRUE); return e; } \
	EXPORT struct exception *THISCALL cxx_copy_##name(struct exception *e, const struct exception *o) { copy##i(e, o); return e; } \
	EXPORT struct exception *THISCALL cxx_assign_##name(struct exception *e, const struct exception *o) { if (e != o) { exception_end(e); copy##i(e, o); } return e; } \
	EXPORT void THISCALL cxx_end_##name(struct exception *e) { e->vft = &own_tables[i][1]; exception_end(e); }
CLASS(exception, 0)
CLASS(bad_cast, 1)
CLASS(bad_typeid, 2)
CLASS(non_rtti, 3)
EXPORT struct exception *THISCALL cxx_new_exception(struct exception *e) { exception_set(e, &own_tables[0][1], NULL, FALSE); return e; }
EXPORT struct exception *THISCALL cxx_static_exception(struct exception *e, const char *const *s, int unused) { (void)unused; exception_set(e, &own_tables[0][1], *s, FALSE); return e; }
EXPORT void THISCALL cxx_default_bad_cast(struct exception *e) { exception_set(e, &own_tables[1][1], "bad cast", TRUE); }
EXPORT void THISCALL cxx_default_bad_typeid(struct exception *e) { exception_set(e, &own_tables[2][1], "bad typeid", TRUE); }
EXPORT const char *THISCALL cxx_what_exception(struct exception *e) { return exception_what(e); }
EXPORT void THISCALL cxx_end_type_info(struct type *t) { (void)t; }
EXPORT int THISCALL cxx_same_type_info(const struct type *a, const struct type *b) { return !strcmp(a->name + 1, b->name + 1); }
EXPORT int THISCALL cxx_differ_type_info(const struct type *a, const struct type *b) { return strcmp(a->name + 1, b->name + 1) != 0; }
EXPORT int THISCALL cxx_before_type_info(const struct type *a, const struct type *b) { return strcmp(a->name + 1, b->name + 1) < 0; }
EXPORT const char *THISCALL cxx_name_type_info(struct type *t) { return __std_type_info_name((struct type *)&t->spare, NULL); }
EXPORT const char *THISCALL cxx_raw_type_info(const struct type *t) { return t->name; }
#endif
