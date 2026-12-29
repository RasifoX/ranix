/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * thread.c: the start of the process and of every thread, and their end.
 *
 * Once ELF code is in the process (OpenGL, X11, sound), any thread may end up
 * in it, and it needs glibc's thread block. Only glibc can make one, so from
 * then on a thread starts as a glibc thread and turns itself into a Windows
 * thread (NtRtxAttachThread). Before that the kernel makes them.
 */
#include "ntdll.h"
#include "fromunix.h"

RTX_START *g_start;
ULONG g_trace;

void leave_thread(void *save, NTSTATUS code) __attribute__((noreturn));         /* entry.S */

static void trace_init(void)
{
	static const struct { const char *name; ULONG bit; } names[] = { { "load", TRACE_LOAD }, { "calls", TRACE_CALLS }, { "stubs", TRACE_STUBS },
		{ "exc", TRACE_EXC }, { "misc", TRACE_MISC }, { "all", ~TRACE_CALLS } };
	const char *s = unix_env("RXWIN_TRACE");
	for (ULONG i = 0; s && i < COUNT(names); i++) if (strstr(s, names[i].name)) g_trace |= names[i].bit;
}

/*
 * What the kernel gave us lies on the stack of the first thread, which may end
 * before the process does. A program started by another one has no Unix
 * environment of its own: it is in the Windows one, see env_make.
 */
static void start_keep(void)
{
	static RTX_START own;
	ULONG n = 0;
	own = *g_start;
	char *path = rx_alloc(strlen(own.exe_path) + 1);
	own.exe_path = memcpy(path, own.exe_path, strlen(own.exe_path));
	while (own.auxv && own.auxv[n * 2]) n++;
	ULONG64 *aux = rx_alloc((n + 1) * 16);
	own.auxv = memcpy(aux, own.auxv, n * 16);
	for (ULONG i = 0; i < n; i++) {
		SIZE_T len = aux[i * 2] == 25 /* AT_RANDOM */ ? 16 : aux[i * 2] == 15 /* AT_PLATFORM */ ? strlen((char *)aux[i * 2 + 1]) + 1 : 0;
		if (len) aux[i * 2 + 1] = (ULONG64)memcpy(rx_alloc(len), (void *)aux[i * 2 + 1], len);
	}
	RTL_USER_PROCESS_PARAMETERS *p = rx_peb()->ProcessParameters;
	if (own.flags & RTX_START_SPAWN && p && p->Environment) own.envp = unix_environment(p->Environment);
	else {
		SIZE_T len = 0;
		for (n = 0; own.envp[n]; n++) len += strlen(own.envp[n]) + 1;
		char **v = rx_alloc((n + 1) * sizeof *v + len), *s = (char *)(v + n + 1);
		for (ULONG i = 0; i < n; i++) { SIZE_T k = strlen(own.envp[i]) + 1; v[i] = memcpy(s, own.envp[i], k); s += k; }
		own.envp = v;
	}
	g_start = &own;
}

/* the first C code of a thread, from LdrInitializeThunk */
void thread_begin(CONTEXT *ctx, void *ntdll, RTX_START *start)
{
	(void)ntdll;
	if (start) {
		g_start = start;
		if (start->flags & RTX_START_STANDIN) {
			g_unix = start->unixside;
			rx_teb()->RxTls[RXTLS_HELPER] = (void *)1;      /* it runs on the main thread of glibc */
		}
		locks_init();
		heap_init();
		start_keep();
		trace_init();
		time_init();
		drives_init();
		params_init();
		loader_init();
	} else tls_thread_init();
	NtContinue(ctx, FALSE);         /* APCs wait until the DLLs know the thread: thread_run */
	fatal("NtContinue came back");
}

typedef DWORD (WINAPI *thread_fn)(void *);

/* from RtlUserThreadStart: every frame of the thread lies above this one */
void thread_run(void *start, void *arg)
{
	/* the first thread was set up by thread_begin, before it had this frame */
	if (start != g_exe->e.EntryPoint || rx_teb()->RxTls[RXTLS_UNIXSP] || rx_teb()->RxTls[RXTLS_NTDLL]) {
		tls_thread_init();
		loader_thread_start();
		NtTestAlert();
	} else if (g_trace & TRACE_LOAD) RtxLog("start %wZ at %p", &g_exe->e.BaseDllName, start);
	RtlExitUserThread(((thread_fn)start)(arg));
}

/* ---- new threads ------------------------------------------------------------------------ */

/* the glibc side of a stack: its thread block, static TLS of libGL and friends, and the calls at the end */
#define UNIX_STACK 0x40000

EXPORT NTSTATUS NTAPI NtCreateThreadEx(PHANDLE out, ACCESS_MASK access, POBJECT_ATTRIBUTES oa, HANDLE process, PVOID start, PVOID arg, ULONG flags,
	SIZE_T zero, SIZE_T commit, SIZE_T reserve, PVOID attrs)
{
	(void)zero;
	if (process != NtCurrentProcess()) return STATUS_NOT_SUPPORTED;
	if (g_unixwant) unixside_start();
	if (!g_unix) return RtxCreateThreadRaw(out, access, oa, process, start, arg, flags, zero, commit, reserve, attrs);
	struct birth b = { .a = { .size = sizeof b.a, .flags = flags & 1 ? RTX_ATTACH_SUSPENDED : 0, .stack_reserve = reserve, .stack_commit = commit, .start = start, .arg = arg },
		.start = start, .arg = arg };
#ifdef _WIN64
	int e = g_unix->thread(born, &b, UNIX_STACK);
#else
	int e = 1;                      /* never here: g_unix is 0 */
#endif
	if (e) return STATUS_INSUFFICIENT_RESOURCES;
	while (!*(void *volatile *)&b.a.thread) lx(LX_futex, &b.a.thread, 128 /* wait, private */, 0, 0, 0, 0);
	if (b.failed) return b.failed;
	HANDLE h = b.a.thread;
	if (oa && (oa->Attributes & OBJ_INHERIT)) {
		OBJECT_HANDLE_FLAG_INFORMATION f = { TRUE, FALSE };
		NtSetInformationObject(h, ObjectHandleFlagInformation, &f, sizeof f);
	}
	/* PS_ATTRIBUTE_LIST: { size, { attribute, size, value, returned }... }; 0x10003 = client id, 0x10004 = TEB */
	if (attrs) {
		const ULONG_PTR *p = attrs;
		for (ULONG_PTR n = (p[0] - 8) / 32, i = 0; i < n; i++) {
			const ULONG_PTR *q = p + 1 + i * 4;
			if (q[0] == 0x10003) *(CLIENT_ID *)q[2] = (CLIENT_ID){ b.a.pid, b.a.tid };
			else if (q[0] == 0x10004) *(void **)q[2] = b.a.teb;
		}
	}
	*out = h;
	return STATUS_SUCCESS;
}

/*
 * Ours: a thread that an ELF library made (sound, a driver) becomes a Windows
 * thread, on the stack it has, before it calls into a DLL. It says
 * STATUS_INVALID_PARAMETER when it is one already.
 */
EXPORT NTSTATUS NTAPI RtxAttachUnixThread(void)
{
	RTX_ATTACH a = { .size = sizeof a, .flags = RTX_ATTACH_NO_STACK };
	void *low, *high;
	if (!g_unix || g_unix->stack(&low, &high)) return STATUS_UNSUCCESSFUL;
	NTSTATUS st = NtRtxAttachThread(&a);
	if (!NT_SUCCESS(st)) return st;
	NtClose(a.thread);
	PTEB t = rx_teb();
	t->NtTib.StackBase = high;
	t->NtTib.StackLimit = t->DeallocationStack = low;
	t->RxTls[RXTLS_UNIXSP] = (void *)1;
	tls_thread_init();
	loader_thread_start();
	return STATUS_SUCCESS;
}

static void thread_forget(void)
{
	fls_thread_exit();
	loader_thread_end();
	tls_thread_free();
	heap_thread_exit();
}

/* and back, before it returns to the library that made it */
EXPORT VOID NTAPI RtxDetachUnixThread(void)
{
	thread_forget();
	NtRtxDetachThread(STATUS_SUCCESS);
}

/* ours: with the ids at once */
EXPORT NTSTATUS NTAPI RtxCreateThread(HANDLE *out, CLIENT_ID *id, void *start, void *arg, ULONG suspended, SIZE_T reserve, SIZE_T commit, BOOL inherit)
{
	ULONG_PTR attrs[5] = { sizeof attrs, 0x10003, sizeof *id, (ULONG_PTR)id, 0 };
	OBJECT_ATTRIBUTES oa;
	InitializeObjectAttributes(&oa, NULL, inherit ? OBJ_INHERIT : 0, NULL, NULL);
	return NtCreateThreadEx(out, THREAD_ALL_ACCESS, &oa, NtCurrentProcess(), start, arg, suspended ? 1 : 0, 0, commit, reserve, attrs);
}

EXPORT NTSTATUS NTAPI RtlCreateUserThread(HANDLE process, PVOID sd, BOOLEAN suspended, ULONG zero, SIZE_T reserve, SIZE_T commit, PVOID start, PVOID arg, PHANDLE out, PCLIENT_ID id)
{
	CLIENT_ID own;
	HANDLE h;
	(void)sd; (void)zero;
	if (process != NtCurrentProcess()) return STATUS_NOT_SUPPORTED;
	NTSTATUS st = RtxCreateThread(&h, id ? id : &own, start, arg, suspended, reserve, commit, FALSE);
	if (!NT_SUCCESS(st)) return st;
	if (out) *out = h; else NtClose(h);
	return st;
}

/* ---- the end ------------------------------------------------------------------------------- */

EXPORT VOID NTAPI RtlExitUserThread(NTSTATUS code)
{
	ULONG last = 0;
	PTEB t = rx_teb();
	NtQueryInformationThread(NtCurrentThread(), ThreadAmILastThread, &last, sizeof last, NULL);
	if (last) RtlExitUserProcess(code);
	thread_forget();
	void *sp = t->RxTls[RXTLS_UNIXSP];
#ifdef _WIN64
	if (sp > (void *)1) leave_thread(sp, code);
#else
	(void)sp;
#endif
	unixside_thread_end();
	NtTerminateThread(NtCurrentThread(), code);
	for (;;) ;
}

EXPORT VOID NTAPI RtlExitUserProcess(NTSTATUS code)
{
	if (!process_ending()) {
		extern WCHAR g_missing[128];
		if (code == ERROR_MOD_NOT_FOUND && g_missing[0]) RtxLog("the program ended with 126, a library it wants is not there; the last one not found: %S", g_missing);
		/* nobody may be stopped while it holds one of these */
		loader_lock();
		RtlAcquirePebLock();
		NtTerminateProcess(NULL, code);         /* all other threads */
		RtlReleasePebLock();
		fls_thread_exit();
		LdrShutdownProcess();
	}
	NtTerminateProcess(NtCurrentProcess(), code);
	for (;;) lx(LX_exit_group, code);
}

EXPORT VOID NTAPI RtlFreeUserStack(PVOID p) { SIZE_T n = 0; NtFreeVirtualMemory(NtCurrentProcess(), &p, &n, MEM_RELEASE); }
EXPORT PTEB NTAPI NtCurrentTebRtx(void) { return rx_teb(); }
EXPORT PPEB NTAPI RtlGetCurrentPeb(void) { return rx_peb(); }
EXPORT ULONG NTAPI RtlGetCurrentProcessorNumber(void) { ULONG c = 0; __asm__ volatile("rdtscp" : "=c"(c) : : "rax", "rdx"); return c & 0xfff; }

EXPORT NTSTATUS NTAPI NtGetCurrentProcessorNumber(void) { return RtlGetCurrentProcessorNumber(); }

EXPORT ULONG NTAPI RtlSetLastWin32ErrorAndNtStatusFromNtStatus(NTSTATUS st)
{
	rx_teb()->LastStatusValue = st;
	return rx_teb()->LastErrorValue = RtlNtStatusToDosError(st);
}
EXPORT VOID NTAPI RtlSetLastWin32Error(ULONG e) { rx_teb()->LastErrorValue = e; }
EXPORT ULONG NTAPI RtlGetLastWin32Error(void) { return rx_teb()->LastErrorValue; }
EXPORT NTSTATUS NTAPI RtlGetLastNtStatus(void) { return rx_teb()->LastStatusValue; }
EXPORT NTSTATUS NTAPI RtlSetThreadErrorMode(ULONG m, PULONG old) { if (old) *old = rx_teb()->HardErrorMode; rx_teb()->HardErrorMode = m; return STATUS_SUCCESS; }
EXPORT ULONG NTAPI RtlGetThreadErrorMode(void) { return rx_teb()->HardErrorMode; }
