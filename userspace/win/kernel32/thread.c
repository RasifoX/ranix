/* SPDX-License-Identifier: EUPL-1.2 */
/* thread.c: threads, their registers and priorities, thread-local storage, fibers, APCs */
#include "k32.h"

EXPORT HANDLE WINAPI CreateRemoteThreadEx(HANDLE process, LPSECURITY_ATTRIBUTES sa, SIZE_T stack, LPTHREAD_START_ROUTINE fn, LPVOID arg, DWORD flags,
	LPPROC_THREAD_ATTRIBUTE_LIST attrs, LPDWORD tid)
{
	CLIENT_ID id;
	HANDLE h;
	BOOL reserve = flags & STACK_SIZE_PARAM_IS_A_RESERVATION;
	(void)attrs;
	if (process != NtCurrentProcess() && GetProcessId(process) != GetCurrentProcessId()) { set_error(ERROR_NOT_SUPPORTED); return NULL; }
	/* a commit size above the reserve of the program raises the reserve */
	SIZE_T want = reserve ? stack : 0;
	if (!reserve && stack > RtlImageNtHeader(rx_peb()->ImageBaseAddress)->OptionalHeader.SizeOfStackReserve) want = UP(stack, 0x100000);
	if (!good(RtxCreateThread(&h, &id, (void *)fn, arg, !!(flags & CREATE_SUSPENDED), want, reserve ? 0 : stack, sa && sa->bInheritHandle))) return NULL;
	if (tid) *tid = (DWORD)(ULONG_PTR)id.UniqueThread;
	return h;
}
EXPORT HANDLE WINAPI CreateRemoteThread(HANDLE p, LPSECURITY_ATTRIBUTES sa, SIZE_T stack, LPTHREAD_START_ROUTINE fn, LPVOID arg, DWORD flags, LPDWORD tid) { return CreateRemoteThreadEx(p, sa, stack, fn, arg, flags, NULL, tid); }
EXPORT HANDLE WINAPI CreateThread(LPSECURITY_ATTRIBUTES sa, SIZE_T stack, LPTHREAD_START_ROUTINE fn, LPVOID arg, DWORD flags, LPDWORD tid) { return CreateRemoteThreadEx(NtCurrentProcess(), sa, stack, fn, arg, flags, NULL, tid); }

EXPORT HANDLE WINAPI OpenThread(DWORD access, WINBOOL inherit, DWORD tid)
{
	CLIENT_ID id = { NULL, (HANDLE)(ULONG_PTR)tid };
	OBJECT_ATTRIBUTES oa;
	HANDLE h;
	InitializeObjectAttributes(&oa, NULL, inherit ? OBJ_INHERIT : 0, NULL, NULL);
	return good(NtOpenThread(&h, access, &oa, &id)) ? h : NULL;
}

EXPORT WINBOOL WINAPI TerminateThread(HANDLE h, DWORD code) { return good(NtTerminateThread(h, code)); }
EXPORT DWORD WINAPI SuspendThread(HANDLE h) { ULONG n; return good(NtSuspendThread(h, &n)) ? n : (DWORD)-1; }
EXPORT DWORD WINAPI ResumeThread(HANDLE h) { ULONG n; return good(NtResumeThread(h, &n)) ? n : (DWORD)-1; }
EXPORT WINBOOL WINAPI GetThreadContext(HANDLE h, LPCONTEXT c) { return good(NtGetContextThread(h, c)); }
EXPORT WINBOOL WINAPI SetThreadContext(HANDLE h, const CONTEXT *c) { return good(NtSetContextThread(h, c)); }
EXPORT DWORD WINAPI GetCurrentThreadId(void) { return (DWORD)(ULONG_PTR)rx_teb()->ClientId.UniqueThread; }
EXPORT HANDLE WINAPI GetCurrentThread(void) { return NtCurrentThread(); }
EXPORT DWORD WINAPI QueueUserAPC(PAPCFUNC fn, HANDLE h, ULONG_PTR arg) { return good(NtQueueApcThread(h, (void *)fn, (void *)arg, NULL, NULL)); }

static BOOL basic(HANDLE h, THREAD_BASIC_INFORMATION *i) { return good(NtQueryInformationThread(h, ThreadBasicInformation, i, sizeof *i, NULL)); }
EXPORT WINBOOL WINAPI GetExitCodeThread(HANDLE h, LPDWORD code) { THREAD_BASIC_INFORMATION i; if (!basic(h, &i)) return FALSE; *code = i.ExitStatus; return TRUE; }
EXPORT DWORD WINAPI GetThreadId(HANDLE h) { THREAD_BASIC_INFORMATION i; return basic(h, &i) ? (DWORD)(ULONG_PTR)i.ClientId.UniqueThread : 0; }
EXPORT DWORD WINAPI GetProcessIdOfThread(HANDLE h) { THREAD_BASIC_INFORMATION i; return basic(h, &i) ? (DWORD)(ULONG_PTR)i.ClientId.UniqueProcess : 0; }

EXPORT int WINAPI GetThreadPriority(HANDLE h)
{
	THREAD_BASIC_INFORMATION i;
	if (!basic(h, &i)) return THREAD_PRIORITY_ERROR_RETURN;
	return i.BasePriority;
}
EXPORT WINBOOL WINAPI SetThreadPriority(HANDLE h, int p) { LONG v = p; return good(NtSetInformationThread(h, ThreadBasePriority, &v, sizeof v)); }
EXPORT WINBOOL WINAPI SetThreadPriorityBoost(HANDLE h, WINBOOL off) { (void)h; (void)off; return TRUE; }
EXPORT WINBOOL WINAPI GetThreadPriorityBoost(HANDLE h, PBOOL off) { (void)h; *off = FALSE; return TRUE; }

EXPORT WINBOOL WINAPI GetThreadTimes(HANDLE h, LPFILETIME c, LPFILETIME e, LPFILETIME k, LPFILETIME u)
{
	KERNEL_USER_TIMES t;
	if (!good(NtQueryInformationThread(h, ThreadTimes, &t, sizeof t, NULL))) return FALSE;
	memcpy(c, &t.CreateTime, 8); memcpy(e, &t.ExitTime, 8); memcpy(k, &t.KernelTime, 8); memcpy(u, &t.UserTime, 8);
	return TRUE;
}
EXPORT WINBOOL WINAPI QueryThreadCycleTime(HANDLE h, PULONG64 c)
{
	KERNEL_USER_TIMES t;
	if (!good(NtQueryInformationThread(h, ThreadTimes, &t, sizeof t, NULL))) return FALSE;
	*c = (t.KernelTime.QuadPart + t.UserTime.QuadPart) * 240;
	return TRUE;
}

EXPORT DWORD_PTR WINAPI SetThreadAffinityMask(HANDLE h, DWORD_PTR mask)
{
	THREAD_BASIC_INFORMATION i;
	if (!basic(h, &i) || !good(NtSetInformationThread(h, ThreadAffinityMask, &mask, sizeof mask))) return 0;
	return i.AffinityMask;
}
EXPORT WINBOOL WINAPI SetThreadGroupAffinity(HANDLE h, const GROUP_AFFINITY *a, PGROUP_AFFINITY old) { DWORD_PTR o = SetThreadAffinityMask(h, a->Mask); if (old) *old = (GROUP_AFFINITY){ .Mask = o }; return o != 0; }
EXPORT WINBOOL WINAPI GetThreadGroupAffinity(HANDLE h, PGROUP_AFFINITY a) { THREAD_BASIC_INFORMATION i; if (!basic(h, &i)) return FALSE; *a = (GROUP_AFFINITY){ .Mask = i.AffinityMask }; return TRUE; }
EXPORT DWORD WINAPI SetThreadIdealProcessor(HANDLE h, DWORD n) { (void)h; (void)n; return 0; }
EXPORT WINBOOL WINAPI SetThreadIdealProcessorEx(HANDLE h, PPROCESSOR_NUMBER n, PPROCESSOR_NUMBER old) { (void)h; (void)n; if (old) memset(old, 0, sizeof *old); return TRUE; }
EXPORT WINBOOL WINAPI GetThreadIdealProcessorEx(HANDLE h, PPROCESSOR_NUMBER n) { (void)h; memset(n, 0, sizeof *n); return TRUE; }

EXPORT HRESULT WINAPI SetThreadDescription(HANDLE h, PCWSTR s) { UNICODE_STRING u; RtlInitUnicodeString(&u, s); NTSTATUS st = NtSetInformationThread(h, ThreadNameInformation, &u, sizeof u); return NT_SUCCESS(st) ? S_OK : HRESULT_FROM_NT(st); }
EXPORT HRESULT WINAPI GetThreadDescription(HANDLE h, PWSTR *out)
{
	BYTE b[600];
	NTSTATUS st = NtQueryInformationThread(h, ThreadNameInformation, b, sizeof b, NULL);
	const UNICODE_STRING *u = (void *)b;
	ULONG n = NT_SUCCESS(st) ? u->Length : 0;
	*out = mem_get(n + 2);
	if (n) memcpy(*out, u->Buffer, n);
	return S_OK;
}
EXPORT WINBOOL WINAPI SetThreadStackGuarantee(PULONG n) { ULONG old = rx_teb()->GuaranteedStackBytes; if (*n) rx_teb()->GuaranteedStackBytes = UP(*n, 4096); *n = old; return TRUE; }
EXPORT VOID WINAPI GetCurrentThreadStackLimits(PULONG_PTR lo, PULONG_PTR hi) { *lo = (ULONG_PTR)rx_teb()->DeallocationStack; *hi = (ULONG_PTR)rx_teb()->NtTib.StackBase; }
EXPORT WINBOOL WINAPI SetThreadInformation(HANDLE h, THREAD_INFORMATION_CLASS c, LPVOID p, DWORD n) { (void)h; (void)c; (void)p; (void)n; return TRUE; }
EXPORT WINBOOL WINAPI GetThreadInformation(HANDLE h, THREAD_INFORMATION_CLASS c, LPVOID p, DWORD n) { (void)h; (void)c; memset(p, 0, n); return TRUE; }
EXPORT WINBOOL WINAPI GetThreadIOPendingFlag(HANDLE h, PBOOL p) { (void)h; *p = FALSE; return TRUE; }

/* ---- TLS: 64 slots in the TEB, 1024 more in a table made when needed ------------------------------- */

static RTL_SRWLOCK tls_lock;
static ULONG tls_bits[(TLS_MINIMUM_AVAILABLE + 1024) / 32] = { 1 };      /* slot 0 stays with the system */

EXPORT DWORD WINAPI TlsAlloc(void)
{
	DWORD r = TLS_OUT_OF_INDEXES;
	AcquireSRWLockExclusive(&tls_lock);
	for (ULONG i = 0; i < COUNT(tls_bits); i++) {
		if (tls_bits[i] == ~0u) continue;
		int b = __builtin_ctz(~tls_bits[i]);
		tls_bits[i] |= 1u << b;
		r = i * 32 + b;
		break;
	}
	ReleaseSRWLockExclusive(&tls_lock);
	if (r == TLS_OUT_OF_INDEXES) set_error(ERROR_NO_MORE_ITEMS);
	else RtxZeroTlsSlot(r);
	return r;
}

EXPORT WINBOOL WINAPI TlsFree(DWORD i)
{
	if (i >= COUNT(tls_bits) * 32 || !(tls_bits[i / 32] >> (i & 31) & 1)) return fail(ERROR_INVALID_PARAMETER);
	RtxZeroTlsSlot(i);
	AcquireSRWLockExclusive(&tls_lock);
	tls_bits[i / 32] &= ~(1u << (i & 31));
	ReleaseSRWLockExclusive(&tls_lock);
	return TRUE;
}

EXPORT LPVOID WINAPI TlsGetValue(DWORD i)
{
	PTEB t = rx_teb();
	t->LastErrorValue = 0;
	if (i < 64) return t->TlsSlots[i];
	if (i >= COUNT(tls_bits) * 32) { set_error(ERROR_INVALID_PARAMETER); return NULL; }
	return t->TlsExpansionSlots ? t->TlsExpansionSlots[i - 64] : NULL;
}

EXPORT WINBOOL WINAPI TlsSetValue(DWORD i, LPVOID v)
{
	PTEB t = rx_teb();
	if (i < 64) { t->TlsSlots[i] = v; return TRUE; }
	if (i >= COUNT(tls_bits) * 32) return fail(ERROR_INVALID_PARAMETER);
	if (!t->TlsExpansionSlots && !(t->TlsExpansionSlots = mem_get(1024 * sizeof(void *)))) return fail(ERROR_NOT_ENOUGH_MEMORY);
	t->TlsExpansionSlots[i - 64] = v;
	return TRUE;
}

EXPORT DWORD WINAPI FlsAlloc(PFLS_CALLBACK_FUNCTION fn) { ULONG i; return good(RtlFlsAlloc(fn, &i)) ? i : FLS_OUT_OF_INDEXES; }
EXPORT WINBOOL WINAPI FlsFree(DWORD i) { return good(RtlFlsFree(i)); }
EXPORT PVOID WINAPI FlsGetValue(DWORD i) { void *v; NTSTATUS st = RtlFlsGetValue(i, &v); if (NT_SUCCESS(st)) set_error(0); else good(st); return v; }
EXPORT WINBOOL WINAPI FlsSetValue(DWORD i, PVOID v) { return good(RtlFlsSetValue(i, v)); }

/* ---- fibers: a stack and the registers a call keeps ------------------------------------------------------- */

struct fiber {
	void *arg;                      /* first: GetFiberData reads it through TEB.NtTib.FiberData */
	void *rsp;
	void *base, *limit, *dealloc;   /* the stack, as in the TEB */
	void *except, *fls;
	LPFIBER_START_ROUTINE fn;
	ULONG guarantee;
	BOOLEAN thread;                 /* made from a thread: the stack is not ours */
};

/* fiber.S: saves the registers on the stack of `from` and continues `to` */
void fiber_switch(void **from, void *to);
void fiber_entry(void);

void fiber_main(void)
{
	struct fiber *f = rx_teb()->NtTib.FiberData;
	f->fn(f->arg);
	/* a fiber that returns ends its thread */
	ExitThread(0);
}

EXPORT LPVOID WINAPI CreateFiberEx(SIZE_T commit, SIZE_T reserve, DWORD flags, LPFIBER_START_ROUTINE fn, LPVOID arg)
{
	struct fiber *f = mem_get(sizeof *f);
	(void)commit; (void)flags;
	if (!f) { set_error(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
	if (!reserve) reserve = RtlImageNtHeader(rx_peb()->ImageBaseAddress)->OptionalHeader.SizeOfStackReserve;
	SIZE_T n = UP(reserve < 0x20000 ? 0x20000 : reserve, 0x10000);
	BYTE *s = VirtualAlloc(NULL, n, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	DWORD old;
	if (!s) { mem_put(f); return NULL; }
	VirtualProtect(s, 0x1000, PAGE_NOACCESS, &old);
	f->arg = arg;
	f->fn = fn;
	f->base = s + n;
	f->limit = s + 0x1000;
	f->dealloc = s;
	f->fls = RtxFlsNew();
#ifdef _WIN64
	/* what fiber_switch pops: 10 xmm registers, mxcsr and x87 control word, 8 registers, return address */
	ULONG64 *sp = (ULONG64 *)(s + n) - 8;
	*--sp = (ULONG64)fiber_entry;
	sp -= 8;
	*--sp = 0x0000027f00001f80;
	*--sp = 0;
	sp -= 20;
#else
	/* mxcsr, x87 control word, exception handlers, 4 registers, return address */
	ULONG *sp = (ULONG *)(s + n) - 24;
	sp[0] = 0x1f80; sp[1] = 0x27f; sp[2] = 0xffffffff;
	sp[7] = (ULONG)fiber_entry;
#endif
	f->rsp = sp;
	return f;
}
EXPORT LPVOID WINAPI CreateFiber(SIZE_T stack, LPFIBER_START_ROUTINE fn, LPVOID arg) { return CreateFiberEx(stack, 0, 0, fn, arg); }

EXPORT LPVOID WINAPI ConvertThreadToFiberEx(LPVOID arg, DWORD flags)
{
	PTEB t = rx_teb();
	(void)flags;
	if (t->SameTebFlags & 4) { set_error(ERROR_ALREADY_FIBER); return NULL; }
	struct fiber *f = mem_get(sizeof *f);
	f->arg = arg;
	f->thread = TRUE;
	f->fls = t->FlsData;
	t->NtTib.FiberData = f;
	t->SameTebFlags |= 4;
	return f;
}
EXPORT LPVOID WINAPI ConvertThreadToFiber(LPVOID arg) { return ConvertThreadToFiberEx(arg, 0); }

EXPORT WINBOOL WINAPI ConvertFiberToThread(void)
{
	PTEB t = rx_teb();
	if (!(t->SameTebFlags & 4)) return fail(ERROR_ALREADY_THREAD);
	t->SameTebFlags &= ~4;
	mem_put(t->NtTib.FiberData);
	t->NtTib.FiberData = NULL;
	return TRUE;
}

EXPORT WINBOOL WINAPI IsThreadAFiber(void) { return !!(rx_teb()->SameTebFlags & 4); }

EXPORT VOID WINAPI SwitchToFiber(LPVOID p)
{
	PTEB t = rx_teb();
	struct fiber *from = t->NtTib.FiberData, *to = p;
	from->base = t->NtTib.StackBase; from->limit = t->NtTib.StackLimit; from->dealloc = t->DeallocationStack;
	from->except = t->NtTib.ExceptionList; from->fls = t->FlsData; from->guarantee = t->GuaranteedStackBytes;
	t->NtTib.StackBase = to->base; t->NtTib.StackLimit = to->limit; t->DeallocationStack = to->dealloc;
	t->NtTib.ExceptionList = to->except; t->FlsData = to->fls; t->GuaranteedStackBytes = to->guarantee;
	t->NtTib.FiberData = to;
	fiber_switch(&from->rsp, to->rsp);
}

EXPORT VOID WINAPI DeleteFiber(LPVOID p)
{
	struct fiber *f = p;
	if (f == rx_teb()->NtTib.FiberData) ExitThread(1);
	if (!f->thread) { RtxFlsDelete(f->fls); VirtualFree(f->dealloc, 0, MEM_RELEASE); }
	mem_put(f);
}
