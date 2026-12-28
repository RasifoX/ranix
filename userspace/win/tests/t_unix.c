/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * t_unix.c: Windows threads that call ELF libraries (as our user32, opengl32
 * and winmm do), and threads of ELF libraries that call into DLLs.
 *
 * Every thread needs a thread block of glibc for itself: errno is the witness.
 * With the argument "late" two threads are there before glibc is.
 */
#include <windows.h>

#define SYSV __attribute__((sysv_abi))
void *WINAPI RtxUnixOpen(const char *);
void *WINAPI RtxUnixSym(void *, const char *);
LONG WINAPI RtxAttachUnixThread(void);
void WINAPI RtxDetachUnixThread(void);
int __cdecl _snprintf(char *, SIZE_T, const char *, ...);

static volatile LONG bad, done;
static void say(const char *f, int line, const char *what)
{
	char b[300];
	DWORD n;
	int k = _snprintf(b, sizeof b, "%s:%d: %s\n", f, line, what);
	WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), b, k, &n, NULL);
}
#define IS(ok) do { InterlockedIncrement(&done); if (!(ok)) { InterlockedIncrement(&bad); say(__FILE__, __LINE__, #ok); } } while (0)

static int *(SYSV *errno_at)(void);
static SYSV int (*u_close)(int);
static double (SYSV *u_cos)(double);
static int (SYSV *u_snprintf)(char *, unsigned long long, const char *, ...);
static int (SYSV *u_thread)(void *, void *, void *(SYSV *)(void *), void *), (SYSV *u_join)(unsigned long long, void **);
static void *(SYSV *u_malloc)(unsigned long long);
static void (SYSV *u_free)(void *);

static HANDLE go;
static int *blocks[64];
static volatile LONG nblocks;
static DWORD tls;

static void functions(void)
{
	errno_at = RtxUnixSym(NULL, "__errno_location");
	u_close = RtxUnixSym(NULL, "close");
	u_snprintf = RtxUnixSym(NULL, "snprintf");
	u_thread = RtxUnixSym(NULL, "pthread_create");
	u_join = RtxUnixSym(NULL, "pthread_join");
	u_malloc = RtxUnixSym(NULL, "malloc");
	u_free = RtxUnixSym(NULL, "free");
	u_cos = RtxUnixSym(RtxUnixOpen("libm.so.6"), "cos");
	IS(errno_at && u_close && u_snprintf && u_thread && u_join && u_malloc && u_free && u_cos);
}

/* ELF code from this thread: its own errno, floating point, memory, registers kept */
static void calls(int seed)
{
	int *e = errno_at();
	char b[80];
	double x = seed + 0.5;
	blocks[InterlockedIncrement(&nblocks) - 1] = e;
	for (int i = 0; i < 2000; i++) {
		*e = seed;
		void *p = u_malloc(100 + i);
		u_free(p);
		if (i % 100 == 0) Sleep(0);
		if (*e != seed) { IS(*e == seed); break; }
	}
	IS(errno_at() == e);
	/* nobody ends before all have been here: a later thread may get the block of one that is gone */
	for (int i = 0; i < 2000 && nblocks < 9; i++) Sleep(5);
	IS(u_close(-1) == -1 && *e == 9);
	u_snprintf(b, sizeof b, "%d %.3f %s", seed, x, "text");
	char want[80];
	_snprintf(want, sizeof want, "%d %d.500 %s", seed, seed, "text");       /* that of ntdll knows no %f */
	IS(!lstrcmpA(b, want));
	IS(u_cos(0) == 1 && u_cos(x) * u_cos(x) <= 1);
}

static DWORD WINAPI early(void *arg)
{
	IS(WaitForSingleObject(go, INFINITE) == WAIT_OBJECT_0);
	calls((int)(ULONG_PTR)arg);
	return 40 + (int)(ULONG_PTR)arg;
}
static DWORD WINAPI spinning(void *arg)
{
	volatile LONG *stop = arg;
	while (!*stop) ;                                /* in user code when glibc comes */
	calls(77);
	return 1;
}
static DWORD WINAPI later(void *arg) { calls((int)(ULONG_PTR)arg); return 7; }

/* a thread of pthread_create: a visitor, unless it registers */
struct visit { int seed, fault; HANDLE event; DWORD id; void *slot; };
static LONG CALLBACK skip_fault(EXCEPTION_POINTERS *e)
{
	/* mov dword ptr [rax], 1 is 6 bytes long */
	if (e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || e->ContextRecord->Rax != 0x40) return EXCEPTION_CONTINUE_SEARCH;
	e->ContextRecord->Rip += 6;
	return EXCEPTION_CONTINUE_EXECUTION;
}
static SYSV void *visitor(void *arg)
{
	struct visit *v = arg;
	LONG st = RtxAttachUnixThread();
	IS(st == 0);
	if (st) return NULL;
	IS(RtxAttachUnixThread() == (LONG)0xC000000D);  /* it is one already */
	v->id = GetCurrentThreadId();
	v->slot = TlsGetValue(tls);
	TlsSetValue(tls, v);
	NT_TIB *t = (NT_TIB *)NtCurrentTeb();
	IS((char *)&v < (char *)t->StackBase && (char *)&v > (char *)t->StackLimit);
	calls(v->seed);
	void *p = HeapAlloc(GetProcessHeap(), 0, 1000);
	IS(p != NULL);
	HeapFree(GetProcessHeap(), 0, p);
	if (v->fault) __asm__ volatile("movl $1, (%0)" : : "a"(0x40) : "memory");
	IS(TlsGetValue(tls) == v);
	SetEvent(v->event);
	RtxDetachUnixThread();
	return v;
}

static BOOL has(const char *s, const char *w) { for (; *s; s++) { int i = 0; while (w[i] && s[i] == w[i]) i++; if (!w[i]) return TRUE; } return FALSE; }

void start(void)
{
	BOOL late = has(GetCommandLineA(), " late");
	static volatile LONG stop;
	HANDLE t[8];
	DWORD code, id;
	go = CreateEventA(NULL, TRUE, FALSE, NULL);
	tls = TlsAlloc();
	if (!late) functions();
	for (int i = 0; i < 2; i++) t[i] = CreateThread(NULL, 0, early, (void *)(ULONG_PTR)(i + 1), 0, &id);
	t[2] = CreateThread(NULL, 0, spinning, (void *)&stop, 0, &id);
	Sleep(20);
	if (late) functions();
	SetEvent(go);
	stop = 1;
	for (int i = 3; i < 8; i++) t[i] = CreateThread(NULL, 0, later, (void *)(ULONG_PTR)(i + 1), 0, &id);
	calls(50);
	for (int i = 0; i < 8; i++) {
		IS(WaitForSingleObject(t[i], 20000) == WAIT_OBJECT_0);
		GetExitCodeThread(t[i], &code);
		IS(code == (i < 2 ? 41u + i : i == 2 ? 1u : 7u));
		CloseHandle(t[i]);
	}
	IS(nblocks == 9);
	for (int i = 0; i < 9; i++) for (int k = 0; k < i; k++) if (blocks[i] == blocks[k]) { IS(blocks[i] != blocks[k]); }

	AddVectoredExceptionHandler(1, skip_fault);
	struct visit v[4];
	unsigned long long p[4];
	void *r;
	for (int i = 0; i < 4; i++) {
		v[i] = (struct visit){ 100 + i, i & 1, CreateEventA(NULL, TRUE, FALSE, NULL), 0, &v };
		IS(u_thread(&p[i], NULL, visitor, &v[i]) == 0);
	}
	for (int i = 0; i < 4; i++) {
		IS(WaitForSingleObject(v[i].event, 20000) == WAIT_OBJECT_0);
		IS(u_join(p[i], &r) == 0 && r == &v[i]);
		IS(v[i].id && v[i].id != GetCurrentThreadId() && v[i].slot == NULL);
	}
	char b[80];
	int n = _snprintf(b, sizeof b, "t_unix%s: %d checks, %d wrong\n", late ? " late" : "", (int)done, (int)bad);
	WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), b, n, &id, NULL);
	ExitProcess(bad != 0);
}
