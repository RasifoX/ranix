/* SPDX-License-Identifier: EUPL-1.2 */
/* debug.c: a small printf, the log (Linux fd 2) and the report of a crash */
#include "ntdll.h"

struct out { char *b; SIZE_T n, max; };

static void put(struct out *o, char c) { if (o->n + 1 < o->max) o->b[o->n] = c; o->n++; }

static void put_num(struct out *o, ULONG64 v, int base, BOOL upper, int width, BOOL zero, BOOL left, BOOL neg)
{
	char t[24];
	int n = 0, pad;
	do { int d = v % base; t[n++] = d < 10 ? '0' + d : (upper ? 'A' : 'a') + d - 10; v /= base; } while (v);
	pad = width - n - neg;
	if (!zero && !left) while (pad-- > 0) put(o, ' ');
	if (neg) put(o, '-');
	if (zero && !left) while (pad-- > 0) put(o, '0');
	while (n) put(o, t[--n]);
	if (left) while (pad-- > 0) put(o, ' ');
}

static void put_wide(struct out *o, const WCHAR *s, SIZE_T n)
{
	char t[8];
	for (SIZE_T i = 0; i < n; i++) {
		int pair = s[i] >= 0xd800 && s[i] < 0xdc00 && i + 1 < n;
		SIZE_T k = utf16_to_8(s + i, 1 + pair, t, sizeof t);
		i += pair;
		for (SIZE_T j = 0; j < k; j++) put(o, t[j]);
	}
}

/* %d %u %x %X %p %s %S/%ls (UTF-16) %c %wZ (UNICODE_STRING) with width, 0, - and l, ll, I64 */
int rx_vsnprintf(char *b, SIZE_T max, const char *f, __builtin_ms_va_list ap)
{
	struct out o = { b, 0, max };
	for (; *f; f++) {
		if (*f != '%') { put(&o, *f); continue; }
		BOOL left = FALSE, zero = FALSE, wide = FALSE;
		int width = 0, prec = -1, size = 4;
		for (f++; *f == '-' || *f == '0'; f++) { if (*f == '-') left = TRUE; else zero = TRUE; }
		if (*f == '*') { width = __builtin_va_arg(ap, int); f++; }
		else for (; *f >= '0' && *f <= '9'; f++) width = width * 10 + *f - '0';
		if (*f == '.') { f++; if (*f == '*') { prec = __builtin_va_arg(ap, int); f++; } else for (prec = 0; *f >= '0' && *f <= '9'; f++) prec = prec * 10 + *f - '0'; }
		if (f[0] == 'I' && f[1] == '6') { size = 8; f += 3; }
		if (*f == 'z') { size = 8; f++; }
		if (*f == 'l') { f++; wide = TRUE; if (*f == 'l') { size = 8; f++; } }
		if (*f == 'w') { f++; wide = TRUE; }
		switch (*f) {
		case 'd': case 'i': {
			LONG64 v = size == 8 ? __builtin_va_arg(ap, LONG64) : __builtin_va_arg(ap, int);
			put_num(&o, v < 0 ? -(ULONG64)v : (ULONG64)v, 10, FALSE, width, zero, left, v < 0);
			break;
		}
		case 'u': case 'x': case 'X':
			put_num(&o, size == 8 ? __builtin_va_arg(ap, ULONG64) : __builtin_va_arg(ap, ULONG), *f == 'u' ? 10 : 16, *f == 'X', width, zero, left, FALSE);
			break;
		case 'p': put_num(&o, (ULONG_PTR)__builtin_va_arg(ap, void *), 16, FALSE, sizeof(void *) * 2, TRUE, FALSE, FALSE); break;
		case 'c': put(&o, __builtin_va_arg(ap, int)); break;
		case 'Z': {
			const UNICODE_STRING *u = __builtin_va_arg(ap, const UNICODE_STRING *);
			if (u && u->Buffer) put_wide(&o, u->Buffer, u->Length / 2);
			break;
		}
		case 'S': wide = TRUE; /* fall through */
		case 's': {
			const char *s = __builtin_va_arg(ap, const char *);
			if (!s) s = wide ? (const char *)L"(null)" : "(null)";
			SIZE_T n = 0;
			while ((prec < 0 || (int)n < prec) && (wide ? ((const WCHAR *)s)[n] : s[n])) n++;
			int pad = width - (int)n;
			if (!left) while (pad-- > 0) put(&o, ' ');
			if (wide) put_wide(&o, (const WCHAR *)s, n);
			else for (SIZE_T i = 0; i < n; i++) put(&o, s[i]);
			if (left) while (pad-- > 0) put(&o, ' ');
			break;
		}
		case 0: f--; break;
		default: put(&o, *f);
		}
	}
	if (max) b[o.n < max ? o.n : max - 1] = 0;
	return o.n;
}

int rx_snprintf(char *b, SIZE_T max, const char *f, ...)
{
	__builtin_ms_va_list ap;
	__builtin_ms_va_start(ap, f);
	int n = rx_vsnprintf(b, max, f, ap);
	__builtin_ms_va_end(ap);
	return n;
}

static void vlog(const char *f, __builtin_ms_va_list ap)
{
	char b[2048];
	int n = rx_snprintf(b, sizeof b, "[%u] ", (ULONG)(ULONG_PTR)rx_teb()->ClientId.UniqueThread);
	n += rx_vsnprintf(b + n, sizeof b - n - 1, f, ap);
	if (n > (int)sizeof b - 2) n = sizeof b - 2;
	b[n++] = '\n';
	lx(LX_write, 2, b, n);
}

EXPORT void RtxLog(const char *f, ...)
{
	__builtin_ms_va_list ap;
	__builtin_ms_va_start(ap, f);
	vlog(f, ap);
	__builtin_ms_va_end(ap);
}

void fatal(const char *f, ...)
{
	__builtin_ms_va_list ap;
	__builtin_ms_va_start(ap, f);
	vlog(f, ap);
	__builtin_ms_va_end(ap);
	NtTerminateProcess(NtCurrentProcess(), STATUS_DLL_INIT_FAILED);
	for (;;) lx(LX_exit_group, 1);
}

/* the nearest exported name below an address, for people who read a crash report */
static const char *near_export(struct module *m, ULONG rva, ULONG *off)
{
	const BYTE *b = m->e.DllBase;
	const char *best = NULL;
	ULONG at = 0;
	if (!m->exp) return NULL;
	const ULONG *f = (const ULONG *)(b + m->exp->AddressOfFunctions), *n = (const ULONG *)(b + m->exp->AddressOfNames);
	const USHORT *o = (const USHORT *)(b + m->exp->AddressOfNameOrdinals);
	for (ULONG i = 0; i < m->exp->NumberOfNames; i++) if (f[o[i]] <= rva && f[o[i]] > at) { at = f[o[i]]; best = (const char *)b + n[i]; }
	*off = rva - at;
	return best;
}

static void log_address(const char *what, ULONG_PTR a)
{
	struct module *m = module_of((void *)a);
	if (!m) { RtxLog("  %s %p", what, a); return; }
	ULONG off = 0, rva = a - (ULONG_PTR)m->e.DllBase;
	const char *n = near_export(m, rva, &off);
	if (n && off < 0x4000) RtxLog("  %s %p  %wZ+%x  (%s+%x)", what, a, &m->e.BaseDllName, rva, n, off);
	else RtxLog("  %s %p  %wZ+%x", what, a, &m->e.BaseDllName, rva);
}

#ifdef _WIN64
void dump_stack(CONTEXT *ctx)
{
	CONTEXT c = *ctx;
	RtxLog("  rax %p rbx %p rcx %p rdx %p", c.Rax, c.Rbx, c.Rcx, c.Rdx);
	RtxLog("  rsi %p rdi %p rbp %p rsp %p", c.Rsi, c.Rdi, c.Rbp, c.Rsp);
	RtxLog("  r8  %p r9  %p r10 %p r11 %p", c.R8, c.R9, c.R10, c.R11);
	RtxLog("  r12 %p r13 %p r14 %p r15 %p", c.R12, c.R13, c.R14, c.R15);
	for (int i = 0; i < 40 && c.Rip; i++) {
		log_address(i ? "from" : "at  ", c.Rip);
		DWORD64 base, frame;
		void *data;
		if (c.Rsp < (DWORD64)rx_teb()->DeallocationStack || c.Rsp >= (DWORD64)rx_teb()->NtTib.StackBase) break;
		RUNTIME_FUNCTION *f = RtlLookupFunctionEntry(c.Rip, &base, NULL);
		if (f) RtlVirtualUnwind(0, base, c.Rip, f, &c, &data, &frame, NULL);
		else { c.Rip = *(DWORD64 *)c.Rsp; c.Rsp += 8; }
	}
}
#else
void dump_stack(CONTEXT *c)
{
	RtxLog("  eax %08x ebx %08x ecx %08x edx %08x", c->Eax, c->Ebx, c->Ecx, c->Edx);
	RtxLog("  esi %08x edi %08x ebp %08x esp %08x", c->Esi, c->Edi, c->Ebp, c->Esp);
	log_address("at  ", c->Eip);
	/* code without frame pointers is passed over */
	for (ULONG i = 0, *bp = (ULONG *)c->Ebp; i < 40 && (ULONG_PTR)bp >= (ULONG_PTR)rx_teb()->DeallocationStack && (ULONG_PTR)(bp + 2) <= (ULONG_PTR)rx_teb()->NtTib.StackBase; i++) {
		log_address("from", bp[1]);
		if ((ULONG *)bp[0] <= bp) break;
		bp = (ULONG *)bp[0];
	}
}
#endif

EXPORT ULONG __cdecl DbgPrint(const char *f, ...)
{
	__builtin_ms_va_list ap;
	__builtin_ms_va_start(ap, f);
	if (g_trace) vlog(f, ap);
	__builtin_ms_va_end(ap);
	return 0;
}

EXPORT VOID NTAPI DbgBreakPoint(void) { __asm__ volatile("int3"); }
EXPORT VOID NTAPI DbgUserBreakPoint(void) { __asm__ volatile("int3"); }

EXPORT ULONG NTAPI RtxTrace(void) { return g_trace; }
EXPORT int _snprintf(char *b, SIZE_T n, const char *f, ...) { __builtin_ms_va_list a; __builtin_ms_va_start(a, f); int r = rx_vsnprintf(b, n, f, a); __builtin_ms_va_end(a); return r; }
