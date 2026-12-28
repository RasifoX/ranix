/* SPDX-License-Identifier: EUPL-1.2 */
/* t_abi32: what only 32-bit programs have: registers after a continued exception, addresses without rip, pointers looked at by the gate */
#include <windows.h>
#include <oleauto.h>
#include "check.h"
#define RAISED 0xE0000001
#define BAD ((void *)16)

static volatile LONG hits;
static DWORD code;
int zero;
struct str { USHORT len, max; const WCHAR *s; };
LONG NTAPI NtQueryObject(HANDLE, int, void *, ULONG, ULONG *);
LONG NTAPI NtWaitForMultipleObjects(ULONG, const HANDLE *, int, BOOLEAN, void *);
LONG NTAPI NtReadFile(HANDLE, HANDLE, void *, void *, void *, void *, ULONG, void *, void *);

static LONG CALLBACK handler(EXCEPTION_POINTERS *p)
{
	code = p->ExceptionRecord->ExceptionCode;
	hits++;
	if (code == RAISED) return EXCEPTION_CONTINUE_EXECUTION;
	if (code != STATUS_INTEGER_DIVIDE_BY_ZERO) return EXCEPTION_CONTINUE_SEARCH;
	p->ContextRecord->Eip += 6;             /* idivl zero */
	return EXCEPTION_CONTINUE_EXECUTION;
}

static void continued(void)
{
	unsigned b = 0x11111111, s = 0x22222222, d = 0x33333333, rec[20] = { RAISED };
	void *f = (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlRaiseException");
	__asm__ volatile("pushl %%ebp; movl $0x44444444, %%ebp; pushl %4; call *%%eax; cmpl $0x44444444, %%ebp; popl %%ebp; je 1f; xorl %%ebx, %%ebx; 1:"
		: "+b"(b), "+S"(s), "+D"(d), "+a"(f) : "c"(rec) : "edx", "memory", "cc");
	IS(hits == 1 && b == 0x11111111 && s == 0x22222222 && d == 0x33333333);
	RaiseException(RAISED, 0, 0, NULL);
	IS(hits == 2);
	__asm__ volatile("xorl %%edx, %%edx; movl $5, %%eax; idivl _zero" : : : "eax", "edx", "cc");
	IS(hits == 3 && code == STATUS_INTEGER_DIVIDE_BY_ZERO);
}

static DWORD WINAPI control_word(void *p) { (void)p; unsigned short cw; __asm__ volatile("fnstcw %0" : "=m"(cw)); return cw; }

/* a bad pointer is an error of the call, the program goes on and nothing was changed */
static void pointers(void)
{
	LONG had;
	DWORD n = 0;
	char b[8];
	HANDLE s = CreateSemaphoreA(NULL, 0, 5, NULL), e = CreateEventA(NULL, TRUE, FALSE, NULL), r, w;
	NOT(ReleaseSemaphore(s, 1, BAD), ERROR_NOACCESS);
	IS(ReleaseSemaphore(s, 1, &had) && had == 0);
	HANDLE f = CreateFileA("ptr.tmp", GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, NULL);
	IS(f != INVALID_HANDLE_VALUE);
	NOT(WriteFile(f, BAD, 8, &n, NULL), ERROR_NOACCESS);
	IS(WriteFile(f, "12345678", 8, &n, NULL) && n == 8 && GetFileSize(f, NULL) == 8 && SetFilePointer(f, 0, NULL, FILE_BEGIN) == 0);
	NOT(ReadFile(f, BAD, 8, &n, NULL), ERROR_NOACCESS);
	void *ro = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READONLY);
	NOT(ReadFile(f, ro, 8, &n, NULL), ERROR_NOACCESS);
	IS(NtReadFile(f, NULL, NULL, NULL, BAD, b, 8, NULL, NULL) == (LONG)STATUS_ACCESS_VIOLATION);
	IS(ReadFile(f, b, 8, &n, NULL) && n == 8 && !memcmp(b, "12345678", 8));
	/* the last bytes of a page and the first of none */
	char *two = VirtualAlloc(NULL, 8192, MEM_RESERVE, PAGE_NOACCESS);
	IS(VirtualAlloc(two, 4096, MEM_COMMIT, PAGE_READWRITE) == two);
	SetFilePointer(f, 0, NULL, FILE_BEGIN);
	NOT(ReadFile(f, two + 4092, 8, &n, NULL), ERROR_NOACCESS);
	IS(ReadFile(f, two + 4088, 8, &n, NULL) && n == 8);
	IS(NtWaitForMultipleObjects(2, BAD, 1, FALSE, NULL) == (LONG)STATUS_ACCESS_VIOLATION);
	IS(CreatePipe(&r, &w, NULL, 0));
	NOT(WriteFile(w, BAD, 4, &n, NULL), ERROR_NOACCESS);
	IS(WriteFile(w, "ab", 2, &n, NULL) && ReadFile(r, b, 8, &n, NULL) && n == 2);
	IS(SetEvent(e) && !WaitForSingleObject(e, 0));
}

static void names(void)
{
	BYTE b[512];
	ULONG n = 0;
	struct str *u = (void *)b;
	HANDLE m = CreateMutexA(NULL, FALSE, "abi32name");
	IS(NtQueryObject(m, 1, b, sizeof b, &n) == 0 && n == 8 + u->max && (BYTE *)u->s == b + 8);
	IS(u->len >= 18 && !memcmp((BYTE *)u->s + u->len - 18, L"abi32name", 18));
	IS(NtQueryObject(m, 2, b, sizeof b, &n) == 0 && u->len == 12 && !memcmp(u->s, L"Mutant", 12) && (BYTE *)u->s == b + 0x60);
}

/* every size an argument can have, in both conventions, and results in st(0) and edx:eax */
static double WINAPI taken(int a, double b, VARIANT v, BYTE c) { return a + b + V_I4(&v) + c; }
static LONGLONG __cdecl taken_c(LONGLONG a, int b) { return a * b; }
static void automation(void)
{
	HMODULE m = LoadLibraryA("oleaut32.dll");
	HRESULT (WINAPI *call)(void *, ULONG_PTR, CALLCONV, VARTYPE, UINT, VARTYPE *, VARIANTARG **, VARIANT *) = (void *)GetProcAddress(m, "DispCallFunc");
	VARIANT a, b, v, c, r, *p[4] = { &a, &b, &v, &c };
	VARTYPE t[4] = { VT_I4, VT_R8, VT_VARIANT, VT_UI1 }, t2[2] = { VT_I8, VT_I4 };
	IS(m && call);
	V_VT(&a) = VT_I4; V_I4(&a) = 1;
	V_VT(&b) = VT_R8; V_R8(&b) = 0.5;
	V_VT(&v) = VT_I4; V_I4(&v) = 100;
	V_VT(&c) = VT_UI1; V_I4(&c) = 0; V_UI1(&c) = 7;
	IS(call(NULL, (ULONG_PTR)taken, CC_STDCALL, VT_R8, 4, t, p, &r) == S_OK && V_VT(&r) == VT_R8 && V_R8(&r) == 108.5);
	V_VT(&b) = VT_I8; V_I8(&b) = 5000000000ll; V_I4(&a) = 3;
	p[0] = &b; p[1] = &a;
	IS(call(NULL, (ULONG_PTR)taken_c, CC_CDECL, VT_I8, 2, t2, p, &r) == S_OK && V_I8(&r) == 15000000000ll);
	LONG (WINAPI *add)(LONG *) = (void *)GetProcAddress(GetModuleHandleA("kernel32.dll"), "InterlockedIncrement");
	LONGLONG (WINAPI *swap)(LONGLONG *, LONGLONG, LONGLONG) = (void *)GetProcAddress(GetModuleHandleA("kernel32.dll"), "InterlockedCompareExchange64");
	LONG n = 41;
	LONGLONG w = 5;
	IS(add && add(&n) == 42 && n == 42);
	IS(swap && swap(&w, 1ll << 40, 5) == 5 && w == 1ll << 40 && swap(&w, 9, 5) == 1ll << 40 && w == 1ll << 40);
}

int main(void)
{
	DWORD c = 0;
	setvbuf(stdout, NULL, _IONBF, 0);
	AddVectoredExceptionHandler(1, handler);
	continued();
	pointers();
	names();
	automation();
	HANDLE h = CreateThread(NULL, 0, control_word, NULL, 0, NULL);
	IS(h && !WaitForSingleObject(h, 5000) && GetExitCodeThread(h, &c) && c == 0x27f);
	return END("abi32");
}
