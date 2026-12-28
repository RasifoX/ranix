/* SPDX-License-Identifier: EUPL-1.2 */
/* stream.c: streams in memory; handing objects from one thread to another; the table of objects for all threads */
#include "com.h"

struct data { LONG refs; HGLOBAL h; ULONGLONG size; BOOL own; SRWLOCK lock; };
struct stream { IStream i; LONG refs; struct data *d; ULONGLONG pos; };

static struct data *data_ref(struct data *d) { InterlockedIncrement(&d->refs); return d; }
static void data_drop(struct data *d) { if (InterlockedDecrement(&d->refs)) return; if (d->own) GlobalFree(d->h); mem_put(d); }

static HRESULT WINAPI s_query(IStream *t, REFIID i, void **o) { if (!o) return E_INVALIDARG; *o = NULL; return SAME(i, &IID_IUnknown) || SAME(i, &IID_ISequentialStream) || SAME(i, &IID_IStream) ? got(o, t) : E_NOINTERFACE; }
static ULONG WINAPI s_addref(IStream *t) { return (ULONG)InterlockedIncrement(&((struct stream *)t)->refs); }
static ULONG WINAPI s_release(IStream *t) { struct stream *s = (struct stream *)t; LONG n = InterlockedDecrement(&s->refs); if (!n) { data_drop(s->d); mem_put(s); } return (ULONG)n; }
static HRESULT WINAPI s_read(IStream *t, void *b, ULONG n, ULONG *got_)
{
	struct stream *s = (struct stream *)t;
	ULONG k = 0;
	if (!b) return STG_E_INVALIDPOINTER;
	AcquireSRWLockShared(&s->d->lock);
	if (s->pos < s->d->size) {
		k = (ULONG)min((ULONGLONG)n, s->d->size - s->pos);
		const BYTE *p = GlobalLock(s->d->h);
		if (p) { memcpy(b, p + s->pos, k); GlobalUnlock(s->d->h); } else k = 0;
		s->pos += k;
	}
	ReleaseSRWLockShared(&s->d->lock);
	if (got_) *got_ = k;
	return k < n ? S_FALSE : S_OK;
}
static HRESULT grow(struct data *d, ULONGLONG n)
{
	if (n <= GlobalSize(d->h)) return S_OK;
	HGLOBAL h = GlobalReAlloc(d->h, (SIZE_T)(n + n / 2 + 256), GMEM_MOVEABLE | GMEM_ZEROINIT);
	if (!h) return STG_E_MEDIUMFULL;
	d->h = h;
	return S_OK;
}
static HRESULT WINAPI s_write(IStream *t, const void *b, ULONG n, ULONG *put)
{
	struct stream *s = (struct stream *)t;
	HRESULT r = S_OK;
	if (put) *put = 0;
	if (!b) return STG_E_INVALIDPOINTER;
	if (!n) return S_OK;
	AcquireSRWLockExclusive(&s->d->lock);
	r = grow(s->d, s->pos + n);
	if (SUCCEEDED(r)) {
		BYTE *p = GlobalLock(s->d->h);
		if (s->pos > s->d->size) memset(p + s->d->size, 0, (SIZE_T)(s->pos - s->d->size));
		memcpy(p + s->pos, b, n);
		GlobalUnlock(s->d->h);
		s->pos += n;
		s->d->size = max(s->d->size, s->pos);
		if (put) *put = n;
	}
	ReleaseSRWLockExclusive(&s->d->lock);
	return r;
}
static HRESULT WINAPI s_seek(IStream *t, LARGE_INTEGER by, DWORD how, ULARGE_INTEGER *at)
{
	struct stream *s = (struct stream *)t;
	LONGLONG p = how == STREAM_SEEK_SET ? 0 : how == STREAM_SEEK_CUR ? (LONGLONG)s->pos : how == STREAM_SEEK_END ? (LONGLONG)s->d->size : -1;
	if (p < 0 || p + by.QuadPart < 0) return STG_E_INVALIDFUNCTION;
	s->pos = (ULONGLONG)(p + by.QuadPart);
	if (at) at->QuadPart = s->pos;
	return S_OK;
}
static HRESULT WINAPI s_setsize(IStream *t, ULARGE_INTEGER n) { struct data *d = ((struct stream *)t)->d; AcquireSRWLockExclusive(&d->lock); HRESULT r = grow(d, n.QuadPart); if (SUCCEEDED(r)) { if (n.QuadPart > d->size) { BYTE *p = GlobalLock(d->h); memset(p + d->size, 0, (SIZE_T)(n.QuadPart - d->size)); GlobalUnlock(d->h); } d->size = n.QuadPart; } ReleaseSRWLockExclusive(&d->lock); return r; }
static HRESULT WINAPI s_copyto(IStream *t, IStream *to, ULARGE_INTEGER n, ULARGE_INTEGER *rd, ULARGE_INTEGER *wr)
{
	BYTE b[4096];
	ULONGLONG a = 0, w = 0;
	HRESULT r = S_OK;
	if (!to) return STG_E_INVALIDPOINTER;
	while (a < n.QuadPart) {
		ULONG k = 0, m = 0;
		s_read(t, b, (ULONG)min(n.QuadPart - a, (ULONGLONG)sizeof b), &k);
		if (!k) break;
		a += k;
		r = IStream_Write(to, b, k, &m);
		w += m;
		if (FAILED(r)) break;
	}
	if (rd) rd->QuadPart = a;
	if (wr) wr->QuadPart = w;
	return r;
}
static HRESULT WINAPI s_commit(IStream *t, DWORD f) { UNUSED(t); UNUSED(f); return S_OK; }
static HRESULT WINAPI s_revert(IStream *t) { UNUSED(t); return S_OK; }
static HRESULT WINAPI s_lock(IStream *t, ULARGE_INTEGER a, ULARGE_INTEGER b, DWORD c) { UNUSED(t); UNUSED(a); UNUSED(b); UNUSED(c); return STG_E_INVALIDFUNCTION; }
static HRESULT WINAPI s_stat(IStream *t, STATSTG *o, DWORD f) { UNUSED(f); if (!o) return STG_E_INVALIDPOINTER; memset(o, 0, sizeof *o); o->type = STGTY_STREAM; o->cbSize.QuadPart = ((struct stream *)t)->d->size; o->grfMode = STGM_READWRITE; return S_OK; }
static HRESULT WINAPI s_clone(IStream *, IStream **);
static IStreamVtbl s_table = { s_query, s_addref, s_release, s_read, s_write, s_seek, s_setsize, s_copyto, s_commit, s_revert, s_lock, s_lock, s_stat, s_clone };
static struct stream *stream_new(struct data *d)
{
	struct stream *s = mem_get(sizeof *s);
	if (s) { s->i.lpVtbl = &s_table; s->refs = 1; s->d = d; }
	return s;
}
static HRESULT WINAPI s_clone(IStream *t, IStream **o)
{
	struct stream *a = (struct stream *)t, *b;
	if (!o) return STG_E_INVALIDPOINTER;
	*o = NULL;
	if (!(b = stream_new(a->d))) return E_OUTOFMEMORY;
	data_ref(a->d);
	b->pos = a->pos;
	*o = &b->i;
	return S_OK;
}

EXPORT HRESULT WINAPI CreateStreamOnHGlobal(HGLOBAL h, WINBOOL own, LPSTREAM *o)
{
	if (!o) return E_INVALIDARG;
	*o = NULL;
	struct data *d = mem_get(sizeof *d);
	if (!d) return E_OUTOFMEMORY;
	d->refs = 1;
	d->own = own;
	d->size = h ? GlobalSize(h) : 0;
	d->h = h ? h : GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, 256);
	struct stream *s = d->h ? stream_new(d) : NULL;
	if (!s) { if (!h && d->h) GlobalFree(d->h); mem_put(d); return E_OUTOFMEMORY; }
	*o = &s->i;
	return S_OK;
}
EXPORT HRESULT WINAPI GetHGlobalFromStream(LPSTREAM t, HGLOBAL *h) { if (!t || !h || t->lpVtbl != &s_table) return E_INVALIDARG; *h = ((struct stream *)t)->d->h; return S_OK; }

/* ---- from one thread to another: the pointer itself, counted once more --------------------------------------------------- */

struct packed { DWORD magic, pid; IUnknown *u; DWORD flags, pad; };
#define PACKED 0x494d5852                                                       /* "RXMI" */

EXPORT HRESULT WINAPI CoMarshalInterface(LPSTREAM s, REFIID i, LPUNKNOWN u, DWORD ctx, LPVOID pv, DWORD f)
{
	void *p;
	UNUSED(pv);
	if (!s || !u) return E_INVALIDARG;
	if (ctx == MSHCTX_DIFFERENTMACHINE) return E_NOTIMPL;
	HRESULT r = IUnknown_QueryInterface(u, i, &p);
	if (FAILED(r)) return r;
	struct packed k = { PACKED, GetCurrentProcessId(), p, f, 0 };
	r = IStream_Write(s, &k, sizeof k, NULL);
	if (FAILED(r)) IUnknown_Release((IUnknown *)p);
	return r;
}
static HRESULT unpack(LPSTREAM s, struct packed *k) { ULONG n = 0; if (!s) return E_INVALIDARG; IStream_Read(s, k, sizeof *k, &n); return n == sizeof *k && k->magic == PACKED && k->pid == GetCurrentProcessId() && k->u ? S_OK : RPC_E_INVALID_OBJREF; }
EXPORT HRESULT WINAPI CoUnmarshalInterface(LPSTREAM s, REFIID i, LPVOID *o)
{
	struct packed k;
	if (!o) return E_INVALIDARG;
	*o = NULL;
	HRESULT r = unpack(s, &k);
	if (FAILED(r)) return r;
	r = SAME(i, &IID_NULL) ? got(o, k.u) : IUnknown_QueryInterface(k.u, i, o);
	if (!(k.flags & (MSHLFLAGS_TABLESTRONG | MSHLFLAGS_TABLEWEAK))) IUnknown_Release(k.u);
	return r;
}
EXPORT HRESULT WINAPI CoReleaseMarshalData(LPSTREAM s) { struct packed k; HRESULT r = unpack(s, &k); if (SUCCEEDED(r)) IUnknown_Release(k.u); return r; }
EXPORT HRESULT WINAPI CoGetMarshalSizeMax(ULONG *n, REFIID i, LPUNKNOWN u, DWORD c, LPVOID p, DWORD f) { UNUSED(i); UNUSED(u); UNUSED(c); UNUSED(p); UNUSED(f); if (!n) return E_INVALIDARG; *n = sizeof(struct packed); return S_OK; }
EXPORT HRESULT WINAPI CoMarshalInterThreadInterfaceInStream(REFIID i, LPUNKNOWN u, LPSTREAM *o)
{
	LARGE_INTEGER z = { 0 };
	if (!o) return E_INVALIDARG;
	HRESULT r = CreateStreamOnHGlobal(NULL, TRUE, o);
	if (FAILED(r)) return r;
	r = CoMarshalInterface(*o, i, u, MSHCTX_INPROC, NULL, MSHLFLAGS_NORMAL);
	if (FAILED(r)) { IStream_Release(*o); *o = NULL; return r; }
	return IStream_Seek(*o, z, STREAM_SEEK_SET, NULL);
}
EXPORT HRESULT WINAPI CoGetInterfaceAndReleaseStream(LPSTREAM s, REFIID i, LPVOID *o) { HRESULT r = CoUnmarshalInterface(s, i, o); if (s) IStream_Release(s); return r; }
EXPORT HRESULT WINAPI CoMarshalHresult(LPSTREAM s, HRESULT h) { return IStream_Write(s, &h, sizeof h, NULL); }
EXPORT HRESULT WINAPI CoUnmarshalHresult(LPSTREAM s, HRESULT *h) { return IStream_Read(s, h, sizeof *h, NULL); }
EXPORT HRESULT WINAPI CoDisconnectObject(LPUNKNOWN u, DWORD r) { UNUSED(u); UNUSED(r); return S_OK; }
EXPORT HRESULT WINAPI CoDisconnectContext(DWORD ms) { UNUSED(ms); return S_OK; }
EXPORT HRESULT WINAPI CoLockObjectExternal(LPUNKNOWN u, WINBOOL on, WINBOOL last) { UNUSED(last); if (!u) return E_INVALIDARG; if (on) IUnknown_AddRef(u); else IUnknown_Release(u); return S_OK; }
EXPORT WINBOOL WINAPI CoIsHandlerConnected(LPUNKNOWN u) { UNUSED(u); return TRUE; }

/* a marshaler for objects any thread may call */
struct ftm { IUnknown inner; IMarshal m; LONG refs; IUnknown *outer; };
#define FTM(p) CONTAINING_RECORD(p, struct ftm, m)
static HRESULT WINAPI fi_query(IUnknown *t, REFIID i, void **o)
{
	struct ftm *f = (struct ftm *)t;
	*o = NULL;
	if (SAME(i, &IID_IUnknown)) return got(o, t);
	return SAME(i, &IID_IMarshal) ? got(o, &f->m) : E_NOINTERFACE;
}
static ULONG WINAPI fi_addref(IUnknown *t) { return (ULONG)InterlockedIncrement(&((struct ftm *)t)->refs); }
static ULONG WINAPI fi_release(IUnknown *t) { LONG n = InterlockedDecrement(&((struct ftm *)t)->refs); if (!n) mem_put(t); return (ULONG)n; }
static IUnknownVtbl fi_table = { fi_query, fi_addref, fi_release };
static HRESULT WINAPI fm_query(IMarshal *t, REFIID i, void **o) { return IUnknown_QueryInterface(FTM(t)->outer, i, o); }
static ULONG WINAPI fm_addref(IMarshal *t) { return IUnknown_AddRef(FTM(t)->outer); }
static ULONG WINAPI fm_release(IMarshal *t) { return IUnknown_Release(FTM(t)->outer); }
static HRESULT WINAPI fm_class(IMarshal *t, REFIID i, void *p, DWORD c, void *q, DWORD f, CLSID *o) { static const CLSID k = { 0x1b, 0, 0, { 0xc0, 0, 0, 0, 0, 0, 0, 0x46 } }; UNUSED(t); UNUSED(i); UNUSED(p); UNUSED(c); UNUSED(q); UNUSED(f); *o = k; return S_OK; }
static HRESULT WINAPI fm_size(IMarshal *t, REFIID i, void *p, DWORD c, void *q, DWORD f, DWORD *n) { UNUSED(t); return CoGetMarshalSizeMax(n, i, p, c, q, f); }
static HRESULT WINAPI fm_put(IMarshal *t, IStream *s, REFIID i, void *p, DWORD c, void *q, DWORD f) { UNUSED(t); return CoMarshalInterface(s, i, p, c, q, f); }
static HRESULT WINAPI fm_get(IMarshal *t, IStream *s, REFIID i, void **o) { UNUSED(t); return CoUnmarshalInterface(s, i, o); }
static HRESULT WINAPI fm_drop(IMarshal *t, IStream *s) { UNUSED(t); return CoReleaseMarshalData(s); }
static HRESULT WINAPI fm_disc(IMarshal *t, DWORD r) { UNUSED(t); UNUSED(r); return S_OK; }
static IMarshalVtbl fm_table = { fm_query, fm_addref, fm_release, fm_class, fm_size, fm_put, fm_get, fm_drop, fm_disc };
EXPORT HRESULT WINAPI CoCreateFreeThreadedMarshaler(LPUNKNOWN outer, LPUNKNOWN *o)
{
	if (!o) return E_INVALIDARG;
	struct ftm *f = mem_get(sizeof *f);
	*o = NULL;
	if (!f) return E_OUTOFMEMORY;
	f->inner.lpVtbl = &fi_table;
	f->m.lpVtbl = &fm_table;
	f->refs = 1;
	f->outer = outer ? outer : &f->inner;
	*o = &f->inner;
	return S_OK;
}
EXPORT HRESULT WINAPI CoGetStandardMarshal(REFIID i, LPUNKNOWN u, DWORD c, LPVOID p, DWORD f, LPMARSHAL *o)
{
	IUnknown *k;
	UNUSED(i); UNUSED(u); UNUSED(c); UNUSED(p); UNUSED(f);
	if (!o) return E_INVALIDARG;
	HRESULT r = CoCreateFreeThreadedMarshaler(NULL, &k);
	if (FAILED(r)) return r;
	r = IUnknown_QueryInterface(k, &IID_IMarshal, (void **)o);
	IUnknown_Release(k);
	return r;
}
EXPORT HRESULT WINAPI CoGetStdMarshalEx(LPUNKNOWN outer, DWORD f, LPUNKNOWN *o) { UNUSED(f); return CoCreateFreeThreadedMarshaler(outer, o); }
struct agile { IAgileReference i; LONG refs; IUnknown *u; };
static HRESULT WINAPI ar_query(IAgileReference *t, REFIID i, void **o) { *o = NULL; return SAME(i, &IID_IUnknown) || SAME(i, &IID_IAgileReference) ? got(o, t) : E_NOINTERFACE; }
static ULONG WINAPI ar_addref(IAgileReference *t) { return (ULONG)InterlockedIncrement(&((struct agile *)t)->refs); }
static ULONG WINAPI ar_release(IAgileReference *t) { struct agile *a = (struct agile *)t; LONG n = InterlockedDecrement(&a->refs); if (!n) { IUnknown_Release(a->u); mem_put(a); } return (ULONG)n; }
static HRESULT WINAPI ar_resolve(IAgileReference *t, REFIID i, void **o) { return IUnknown_QueryInterface(((struct agile *)t)->u, i, o); }
static IAgileReferenceVtbl ar_table = { ar_query, ar_addref, ar_release, ar_resolve };
EXPORT HRESULT WINAPI RoGetAgileReference(int f, REFIID i, IUnknown *u, IAgileReference **o)
{
	UNUSED(f); UNUSED(i);
	if (!u || !o) return E_INVALIDARG;
	struct agile *a = mem_get(sizeof *a);
	if (!a) return E_OUTOFMEMORY;
	a->i.lpVtbl = &ar_table;
	a->refs = 1;
	a->u = u;
	IUnknown_AddRef(u);
	*o = &a->i;
	return S_OK;
}

/* ---- objects under a number, for every thread ------------------------------------------------------------------------------- */

static struct entry { DWORD cookie; IUnknown *u; } *git;
static int ngit, rgit;
static DWORD gitnext = 0x100;
static SRWLOCK gitlock = SRWLOCK_INIT;
static HRESULT WINAPI g_query(IGlobalInterfaceTable *t, REFIID i, void **o) { *o = NULL; return SAME(i, &IID_IUnknown) || SAME(i, &IID_IGlobalInterfaceTable) ? got(o, t) : E_NOINTERFACE; }
static ULONG WINAPI g_ref(IGlobalInterfaceTable *t) { UNUSED(t); return 2; }
static HRESULT WINAPI g_add(IGlobalInterfaceTable *t, IUnknown *u, REFIID i, DWORD *c)
{
	void *p;
	UNUSED(t);
	if (!u || !c) return E_INVALIDARG;
	HRESULT r = IUnknown_QueryInterface(u, i, &p);
	if (FAILED(r)) return r;
	AcquireSRWLockExclusive(&gitlock);
	if (ngit == rgit) { struct entry *e = mem_grow(git, (SIZE_T)(rgit + 32) * sizeof *e); if (e) { git = e; rgit += 32; } }
	if (ngit < rgit) { *c = gitnext++; git[ngit++] = (struct entry){ *c, p }; } else r = E_OUTOFMEMORY;
	ReleaseSRWLockExclusive(&gitlock);
	if (FAILED(r)) IUnknown_Release((IUnknown *)p);
	return r;
}
static HRESULT WINAPI g_drop(IGlobalInterfaceTable *t, DWORD c)
{
	IUnknown *u = NULL;
	UNUSED(t);
	AcquireSRWLockExclusive(&gitlock);
	for (int i = 0; i < ngit; i++) if (git[i].cookie == c) { u = git[i].u; git[i] = git[--ngit]; break; }
	ReleaseSRWLockExclusive(&gitlock);
	if (!u) return E_INVALIDARG;
	IUnknown_Release(u);
	return S_OK;
}
static HRESULT WINAPI g_get(IGlobalInterfaceTable *t, DWORD c, REFIID i, void **o)
{
	IUnknown *u = NULL;
	UNUSED(t);
	if (!o) return E_INVALIDARG;
	*o = NULL;
	AcquireSRWLockShared(&gitlock);
	for (int k = 0; k < ngit; k++) if (git[k].cookie == c) { u = git[k].u; IUnknown_AddRef(u); break; }
	ReleaseSRWLockShared(&gitlock);
	if (!u) return E_INVALIDARG;
	HRESULT r = IUnknown_QueryInterface(u, i, o);
	IUnknown_Release(u);
	return r;
}
static IGlobalInterfaceTableVtbl g_table = { g_query, g_ref, g_ref, g_add, g_drop, g_get };
static IGlobalInterfaceTable the_git = { &g_table };
static HRESULT WINAPI gc_query(IClassFactory *t, REFIID i, void **o) { *o = NULL; return SAME(i, &IID_IUnknown) || SAME(i, &IID_IClassFactory) ? got(o, t) : E_NOINTERFACE; }
static ULONG WINAPI gc_ref(IClassFactory *t) { UNUSED(t); return 2; }
static HRESULT WINAPI gc_make(IClassFactory *t, IUnknown *outer, REFIID i, void **o) { UNUSED(t); return outer ? CLASS_E_NOAGGREGATION : g_query(&the_git, i, o); }
static HRESULT WINAPI gc_lock(IClassFactory *t, BOOL on) { UNUSED(t); UNUSED(on); return S_OK; }
static IClassFactoryVtbl gc_table = { gc_query, gc_ref, gc_ref, gc_make, gc_lock };
static IClassFactory gc = { &gc_table };
HRESULT git_class(REFIID i, void **o) { return gc_query(&gc, i, o); }
