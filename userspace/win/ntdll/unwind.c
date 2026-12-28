/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * unwind.c: function tables and the virtual unwinder, after "x64 exception
 * handling" in the Microsoft C++ documentation: UNWIND_INFO, unwind codes,
 * epilogue detection, chained entries, dynamic tables of JIT compilers.
 */
#include "ntdll.h"

struct uinfo {
	BYTE version : 3, flags : 5;
	BYTE prolog, ncodes;
	BYTE frreg : 4, froff : 4;
	struct { BYTE off, op : 4, info : 4; } code[1];
};

enum { PUSH_NONVOL, ALLOC_LARGE, ALLOC_SMALL, SET_FPREG, SAVE_NONVOL, SAVE_NONVOL_FAR, EPILOG, SPARE, SAVE_XMM128, SAVE_XMM128_FAR, PUSH_MACHFRAME };

/* ---- where is the table for an address --------------------------------------- */

struct range {                          /* sorted by start */
	ULONG64 start, end, base;
	RUNTIME_FUNCTION *table;
	volatile ULONG *count;          /* growable tables grow */
	ULONG n;
	PGET_RUNTIME_FUNCTION_CALLBACK call;
	void *arg, *id;
};

static struct range *ranges;
static ULONG nranges, capranges;
static RTL_SRWLOCK rlock;

static BOOL range_add(struct range r)
{
	RtlAcquireSRWLockExclusive(&rlock);
	if (nranges == capranges) {
		ULONG cap = capranges ? capranges * 2 : 64;
		struct range *n = rx_alloc(cap * sizeof *n);
		if (!n) { RtlReleaseSRWLockExclusive(&rlock); return FALSE; }
		if (nranges) memcpy(n, ranges, nranges * sizeof *n);
		rx_free(ranges);
		ranges = n;
		capranges = cap;
	}
	ULONG i = nranges;
	for (; i && ranges[i - 1].start > r.start; i--) ranges[i] = ranges[i - 1];
	ranges[i] = r;
	nranges++;
	RtlReleaseSRWLockExclusive(&rlock);
	return TRUE;
}

static BOOL range_del(void *id)
{
	BOOL hit = FALSE;
	RtlAcquireSRWLockExclusive(&rlock);
	for (ULONG i = 0; i < nranges; i++) {
		if (ranges[i].id != id) continue;
		memmove(ranges + i, ranges + i + 1, (nranges - i - 1) * sizeof *ranges);
		nranges--;
		hit = TRUE;
		break;
	}
	RtlReleaseSRWLockExclusive(&rlock);
	return hit;
}

void functable_add_module(struct module *m)
{
	ULONG64 b = (ULONG64)m->e.DllBase;
	range_add((struct range){ b, b + m->e.SizeOfImage, b, m->pdata, NULL, m->npdata, NULL, NULL, m });
}

void functable_del_module(struct module *m) { range_del(m); }

static RUNTIME_FUNCTION *search(RUNTIME_FUNCTION *t, ULONG n, ULONG rva)
{
	ULONG lo = 0, hi = n;
	while (lo < hi) {
		ULONG m = (lo + hi) / 2;
		if (rva < t[m].BeginAddress) hi = m;
		else if (rva >= t[m].EndAddress) lo = m + 1;
		else return &t[m];
	}
	return NULL;
}

EXPORT PRUNTIME_FUNCTION NTAPI RtlLookupFunctionEntry(DWORD64 pc, PDWORD64 base, PUNWIND_HISTORY_TABLE history)
{
	struct range r = { 0 };
	(void)history;
	*base = 0;
	RtlAcquireSRWLockShared(&rlock);
	/* ranges can overlap (a JIT heap inside another): the latest start wins */
	ULONG lo = 0, hi = nranges;
	while (lo < hi) { ULONG m = (lo + hi) / 2; if (ranges[m].start <= pc) lo = m + 1; else hi = m; }
	while (lo--) if (pc < ranges[lo].end) { r = ranges[lo]; break; }
	RtlReleaseSRWLockShared(&rlock);
	if (!r.end) return NULL;
	*base = r.base;
	if (r.call) return r.call(pc, r.arg);
	if (!r.table) return NULL;
	RUNTIME_FUNCTION *f = search(r.table, r.count ? *r.count : r.n, pc - r.base);
	/* an entry can point at another entry (low bit set) */
	if (f && (f->UnwindData & 1)) f = (RUNTIME_FUNCTION *)(r.base + (f->UnwindData & ~1u));
	return f;
}

EXPORT BOOLEAN __cdecl RtlAddFunctionTable(PRUNTIME_FUNCTION t, DWORD n, DWORD64 base)
{
	if (!n) return FALSE;
	ULONG lo = t[0].BeginAddress, hi = 0;
	BOOL sorted = TRUE;
	for (ULONG i = 0; i < n; i++) {
		if (t[i].BeginAddress < lo) lo = t[i].BeginAddress;
		if (t[i].EndAddress > hi) hi = t[i].EndAddress;
		if (i && t[i].BeginAddress < t[i - 1].BeginAddress) sorted = FALSE;
	}
	RUNTIME_FUNCTION *s = t;
	if (!sorted) {
		s = rx_alloc(n * sizeof *s);
		for (ULONG i = 0, j; i < n; i++) { for (j = i; j && s[j - 1].BeginAddress > t[i].BeginAddress; j--) s[j] = s[j - 1]; s[j] = t[i]; }
	}
	return range_add((struct range){ base + lo, base + hi, base, s, NULL, n, NULL, NULL, t });
}

EXPORT BOOLEAN __cdecl RtlDeleteFunctionTable(PRUNTIME_FUNCTION t) { return range_del(t); }

EXPORT BOOLEAN __cdecl RtlInstallFunctionTableCallback(DWORD64 id, DWORD64 base, DWORD len, PGET_RUNTIME_FUNCTION_CALLBACK call, PVOID arg, PCWSTR dll)
{
	(void)dll;              /* only an out-of-process debugger needs it */
	return range_add((struct range){ base, base + len, base, NULL, NULL, 0, call, arg, (void *)id });
}

EXPORT DWORD NTAPI RtlAddGrowableFunctionTable(PVOID *out, PRUNTIME_FUNCTION t, DWORD n, DWORD max, ULONG_PTR start, ULONG_PTR end)
{
	ULONG *count = rx_alloc(8);
	(void)max;
	if (!count) return STATUS_NO_MEMORY;
	*count = n;
	*out = count;
	return range_add((struct range){ start, end, start, t, count, 0, NULL, NULL, count }) ? STATUS_SUCCESS : STATUS_NO_MEMORY;
}

EXPORT VOID NTAPI RtlGrowFunctionTable(PVOID id, DWORD n) { InterlockedExchange((LONG *)id, n); }
EXPORT VOID NTAPI RtlDeleteGrowableFunctionTable(PVOID id) { if (range_del(id)) rx_free(id); }

/* ---- the unwinder ------------------------------------------------------------------ */

static inline ULONG64 *greg(CONTEXT *c, int r) { return &c->Rax + r; }

static inline ULONG slots(int op, int info)
{
	switch (op) {
	case ALLOC_LARGE: return info ? 3 : 2;
	case SAVE_NONVOL: case SAVE_XMM128: return 2;
	case SAVE_NONVOL_FAR: case SAVE_XMM128_FAR: return 3;
	default: return 1;
	}
}

/*
 * Inside an epilogue the unwind codes no longer hold: what is left of it is
 * executed instead. An epilogue is: add rsp,n or lea rsp,[fp+n]; pops; ret or
 * a jump out of the function.
 */
static BOOL run_epilogue(CONTEXT *c, const RUNTIME_FUNCTION *f, ULONG64 base, const struct uinfo *u, KNONVOLATILE_CONTEXT_POINTERS *kp)
{
	const BYTE *p = (const BYTE *)c->Rip;
	CONTEXT t;
	if (p[0] == 0x48 && p[1] == 0x83 && p[2] == 0xc4) p += 4;               /* add rsp, imm8 */
	else if (p[0] == 0x48 && p[1] == 0x81 && p[2] == 0xc4) p += 7;          /* add rsp, imm32 */
	else if ((p[0] & 0xfe) == 0x48 && p[1] == 0x8d && (p[2] & 0x38) == 0x20) {      /* lea rsp, [fp + n] */
		if (!u->frreg || ((p[2] & 7) | (p[0] & 1) << 3) != u->frreg) return FALSE;
		int mod = p[2] >> 6;
		p += 3 + ((p[2] & 7) == 4) + (mod == 1 ? 1 : mod == 2 ? 4 : 0);
		if (mod == 3) return FALSE;
	}
	const BYTE *pops = p;
	while ((p[0] & 0xf8) == 0x58 || (p[0] == 0x41 && (p[1] & 0xf8) == 0x58)) p += p[0] == 0x41 ? 2 : 1;
	if (p[0] == 0xf3) p++;                                                  /* rep ret, bnd */
	if (p[0] == 0xf2) p++;
	if (p[0] == 0xeb || p[0] == 0xe9) {
		ULONG64 to = p[0] == 0xeb ? (ULONG64)p + 2 + (signed char)p[1] : (ULONG64)p + 5 + *(const UNALIGNED LONG *)(p + 1);
		/* a jump back to the start is a loop only when nothing was popped */
		if (to > base + f->BeginAddress && to < base + f->EndAddress) return FALSE;
	} else if (p[0] == 0xff && p[1] == 0x25) ;                              /* jmp [rip + n] */
	else if ((p[0] & 0xf8) == 0x48 && p[1] == 0xff && (p[2] & 0x38) == 0x20) ;      /* rex jmp r/m */
	else if (p[0] != 0xc3 && p[0] != 0xc2) return FALSE;

	/* it is one: do the rest of it */
	t = *c;
	p = (const BYTE *)c->Rip;
	if (p != pops) {
		if (p[1] == 0x83) t.Rsp += (signed char)p[3];
		else if (p[1] == 0x81) t.Rsp += *(const UNALIGNED LONG *)(p + 3);
		else {
			int mod = p[2] >> 6, sib = (p[2] & 7) == 4;
			t.Rsp = *greg(&t, u->frreg) + (mod == 1 ? (signed char)p[3 + sib] : mod == 2 ? *(const UNALIGNED LONG *)(p + 3 + sib) : 0);
		}
	}
	for (p = pops; (p[0] & 0xf8) == 0x58 || (p[0] == 0x41 && (p[1] & 0xf8) == 0x58); p++) {
		int r = p[0] & 7;
		if (p[0] == 0x41) { p++; r = (p[0] & 7) + 8; }
		if (kp) kp->IntegerContext[r] = (ULONG64 *)t.Rsp;
		*greg(&t, r) = *(ULONG64 *)t.Rsp;
		t.Rsp += 8;
	}
	t.Rip = *(ULONG64 *)t.Rsp;
	t.Rsp += 8;
	*c = t;
	return TRUE;
}

/* undo one entry's codes that lie before `off`; TRUE when a machine frame gave rip and rsp */
static BOOL run_codes(CONTEXT *c, const struct uinfo *u, ULONG off, ULONG64 frame, KNONVOLATILE_CONTEXT_POINTERS *kp)
{
	BOOL mach = FALSE;
	for (ULONG i = 0; i < u->ncodes; ) {
		int op = u->code[i].op, info = u->code[i].info;
		ULONG n = slots(op, info);
		const USHORT *d = (const USHORT *)&u->code[i];
		if (u->code[i].off > off && op != EPILOG) { i += n; continue; }
		switch (op) {
		case PUSH_NONVOL:
			if (kp) kp->IntegerContext[info] = (ULONG64 *)c->Rsp;
			*greg(c, info) = *(ULONG64 *)c->Rsp;
			c->Rsp += 8;
			break;
		case ALLOC_LARGE: c->Rsp += info ? *(const UNALIGNED ULONG *)(d + 1) : d[1] * 8u; break;
		case ALLOC_SMALL: c->Rsp += info * 8 + 8; break;
		case SET_FPREG: c->Rsp = *greg(c, u->frreg) - u->froff * 16; break;
		case SAVE_NONVOL: case SAVE_NONVOL_FAR: {
			ULONG64 at = frame + (op == SAVE_NONVOL ? d[1] * 8u : *(const UNALIGNED ULONG *)(d + 1));
			if (kp) kp->IntegerContext[info] = (ULONG64 *)at;
			*greg(c, info) = *(ULONG64 *)at;
			break;
		}
		case SAVE_XMM128: case SAVE_XMM128_FAR: {
			ULONG64 at = frame + (op == SAVE_XMM128 ? d[1] * 16u : *(const UNALIGNED ULONG *)(d + 1));
			if (kp) kp->FloatingContext[info] = (M128A *)at;
			(&c->Xmm0)[info] = *(M128A *)at;
			break;
		}
		case PUSH_MACHFRAME: {
			ULONG64 *m = (ULONG64 *)(c->Rsp + (info ? 8 : 0));
			c->Rip = m[0];
			c->Rsp = m[3];
			mach = TRUE;
			break;
		}
		default: break;         /* version 2 epilogue descriptions: the code itself is read instead */
		}
		i += n;
	}
	return mach;
}

EXPORT PEXCEPTION_ROUTINE NTAPI RtlVirtualUnwind(DWORD type, DWORD64 base, DWORD64 pc, PRUNTIME_FUNCTION f, PCONTEXT c, PVOID *data, PDWORD64 frame,
	PKNONVOLATILE_CONTEXT_POINTERS kp)
{
	const struct uinfo *u = (const struct uinfo *)(base + f->UnwindData);
	ULONG off = pc - base - f->BeginAddress;
	*data = NULL;
	/* the establisher frame: rsp after the prologue, or what the frame register says once it is set */
	*frame = c->Rsp;
	if (u->frreg) {
		BOOL set = off >= u->prolog || (u->flags & UNW_FLAG_CHAININFO);
		for (ULONG i = 0; !set && i < u->ncodes; i += slots(u->code[i].op, u->code[i].info))
			if (u->code[i].op == SET_FPREG && u->code[i].off <= off) set = TRUE;
		if (set) *frame = *greg(c, u->frreg) - u->froff * 16;
	}
	if (off >= u->prolog || (u->flags & UNW_FLAG_CHAININFO)) {
		c->Rip = pc;
		if (run_epilogue(c, f, base, u, kp)) return NULL;
	}
	const struct uinfo *own = u;
	BOOL mach = FALSE;
	for (ULONG o = off; ; o = ~0u) {
		mach = run_codes(c, u, o, *frame, kp);
		if (!(u->flags & UNW_FLAG_CHAININFO)) break;
		const RUNTIME_FUNCTION *next = (const RUNTIME_FUNCTION *)&u->code[(u->ncodes + 1) & ~1];
		u = (const struct uinfo *)(base + next->UnwindData);
	}
	if (!mach) { c->Rip = *(ULONG64 *)c->Rsp; c->Rsp += 8; }
	/* the handler belongs to the function body: not to its prologue */
	if ((own->flags & type) && !(own->flags & UNW_FLAG_CHAININFO) && off >= own->prolog) {
		const ULONG *h = (const ULONG *)&own->code[(own->ncodes + 1) & ~1];
		*data = (void *)(h + 1);
		return (PEXCEPTION_ROUTINE)(base + *h);
	}
	if ((own->flags & UNW_FLAG_CHAININFO) && (u->flags & type)) {
		const ULONG *h = (const ULONG *)&u->code[(u->ncodes + 1) & ~1];
		*data = (void *)(h + 1);
		return (PEXCEPTION_ROUTINE)(base + *h);
	}
	return NULL;
}

EXPORT USHORT NTAPI RtlCaptureStackBackTrace(DWORD skip, DWORD max, PVOID *out, PDWORD hash)
{
	CONTEXT c;
	ULONG n = 0, h = 0;
	RtlCaptureContext(&c);
	for (ULONG i = 0; n < max && c.Rip; i++) {
		DWORD64 base, frame;
		void *data;
		if (i > skip) { out[n++] = (void *)c.Rip; h += (ULONG)c.Rip; }
		if (c.Rsp < (DWORD64)rx_teb()->DeallocationStack || c.Rsp >= (DWORD64)rx_teb()->NtTib.StackBase) break;
		RUNTIME_FUNCTION *f = RtlLookupFunctionEntry(c.Rip, &base, NULL);
		if (f) RtlVirtualUnwind(0, base, c.Rip, f, &c, &data, &frame, NULL);
		else { c.Rip = *(DWORD64 *)c.Rsp; c.Rsp += 8; }
	}
	if (hash) *hash = h;
	return n;
}

EXPORT PVOID NTAPI RtlPcToFileHeader(PVOID pc, PVOID *base)
{
	struct module *m = module_of(pc);
	return *base = m ? m->e.DllBase : NULL;
}
