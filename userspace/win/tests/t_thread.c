/* SPDX-License-Identifier: EUPL-1.2 */
/* t_thread: threads that start threads, many of them, stopped and ended from outside at any moment; built for both widths */
#include <windows.h>
#include "check.h"

static volatile LONG stop, faults, running;

static DWORD WINAPI nothing(void *p) { return (DWORD)(ULONG_PTR)p; }

static DWORD WINAPI chain(void *p)
{
	DWORD n = (DWORD)(ULONG_PTR)p, c = 0;
	if (!n) return 1;
	HANDLE h = CreateThread(NULL, 0, chain, (void *)(ULONG_PTR)(n - 1), 0, NULL);
	if (!h) return 0;
	WaitForSingleObject(h, 20000);
	GetExitCodeThread(h, &c);
	CloseHandle(h);
	return c ? c + 1 : 0;
}

static LONG CALLBACK handler(EXCEPTION_POINTERS *p)
{
	if (p->ExceptionRecord->ExceptionCode != STATUS_ACCESS_VIOLATION || p->ExceptionRecord->ExceptionInformation[1] != 16) return EXCEPTION_CONTINUE_SEARCH;
	InterlockedIncrement(&faults);
#ifdef _WIN64
	p->ContextRecord->Rip += 2;
#else
	p->ContextRecord->Eip += 2;
#endif
	return EXCEPTION_CONTINUE_EXECUTION;
}

/* calls, faults, memory: whatever takes a lock somewhere */
static DWORD WINAPI busy(void *p)
{
	HANDLE e = CreateEventA(NULL, FALSE, FALSE, NULL);
	for (unsigned n = 1; !stop; n++) {
		running = 1;
		SetEvent(e);
		if (WaitForSingleObject(e, 5000)) return 2;
		if (p && n % 16 == 0) __asm__ volatile("movl %%ecx, (%0)" : : "a"((size_t)16) : "memory");
		if (n % 8 == 0) { void *m = VirtualAlloc(NULL, 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); if (!m || !VirtualFree(m, 0, MEM_RELEASE)) return 3; }
		if (n % 8 == 4) { HANDLE m = CreateMutexA(NULL, TRUE, NULL); if (!m || !ReleaseMutex(m) || !CloseHandle(m)) return 4; }
	}
	CloseHandle(e);
	return 1;
}

static void stopped(void)
{
	HANDLE h[4];
	DWORD c, before = GetTickCount();
	LONG k = 0;
	stop = 0;
	for (int i = 0; i < 4; i++) h[i] = CreateThread(NULL, 0, busy, (void *)(ULONG_PTR)(i & 1), 0, NULL);
	while (GetTickCount() - before < 3000) for (int i = 0; i < 4; i++, k++) {
		CONTEXT x = { .ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER };
		if (SuspendThread(h[i]) != 0) { IS(!"SuspendThread"); return; }
		/* nobody waits for what the system had for the stopped one (locks of the program are another matter: no malloc here) */
		void *m = VirtualAlloc(NULL, 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
		if (!m || !VirtualFree(m, 0, MEM_RELEASE)) IS(!"VirtualAlloc");
		if (k % 16 < 4 && !GetThreadContext(h[i], &x)) IS(!"GetThreadContext");
		if (ResumeThread(h[i]) != 1) { IS(!"ResumeThread"); return; }
	}
	stop = 1;
	IS(WaitForMultipleObjects(4, h, TRUE, 20000) == WAIT_OBJECT_0);
	for (int i = 0; i < 4; i++) { c = 0; IS(GetExitCodeThread(h[i], &c)); if (c != 1) printf("thread %d ended with %lu\n", i, c); IS(c == 1); CloseHandle(h[i]); }
	IS(k > 50 && faults > 0);
}

static void ended(void)
{
	stop = 0;
	for (int i = 0; i < 60; i++) {
		DWORD c = 0;
		running = 0;
		HANDLE h = CreateThread(NULL, 0, busy, NULL, 0, NULL);
		/* not before it runs, and without faults: what the program's own side holds at its end stays held, as on Windows */
		while (!running) Sleep(0);
		Sleep(i % 4);
		if (i % 3 == 0) IS(SuspendThread(h) == 0);
		IS(TerminateThread(h, 8));
		IS(WaitForSingleObject(h, 5000) == 0 && GetExitCodeThread(h, &c) && c == 8);
		CloseHandle(h);
	}
}

/* one that waits in a call can be stopped, and does not go on when its wait is over */
static HANDLE gate_event;
static volatile LONG through;
static DWORD WINAPI waiter(void *p) { (void)p; WaitForSingleObject(gate_event, INFINITE); through = 1; return 0; }
static void waiting(void)
{
	gate_event = CreateEventA(NULL, TRUE, FALSE, NULL);
	HANDLE h = CreateThread(NULL, 0, waiter, NULL, 0, NULL);
	Sleep(50);
	IS(SuspendThread(h) == 0 && SuspendThread(h) == 1);
	SetEvent(gate_event);
	Sleep(50);
	IS(!through && ResumeThread(h) == 2);
	Sleep(20);
	IS(!through && ResumeThread(h) == 1);
	IS(WaitForSingleObject(h, 5000) == 0 && through);
	NOT(SuspendThread(h) != (DWORD)-1, ERROR_ACCESS_DENIED);
	CloseHandle(h);
}

static void registers(void)
{
	DWORD c = 0;
	CONTEXT x = { .ContextFlags = CONTEXT_CONTROL };
	ULONG_PTR top = (ULONG_PTR)&x + 65536, sp;
	IS(GetThreadContext(GetCurrentThread(), &x));
#ifdef _WIN64
	sp = x.Rsp;
#else
	sp = x.Esp;
#endif
	IS(sp < top && sp > top - 131072);
	HANDLE h = CreateThread(NULL, 0, nothing, (void *)5, CREATE_SUSPENDED, NULL);
	IS(WaitForSingleObject(h, 50) == WAIT_TIMEOUT && ResumeThread(h) == 1 && WaitForSingleObject(h, 5000) == 0 && GetExitCodeThread(h, &c) && c == 5);
	CloseHandle(h);
	IS(SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL) && GetThreadPriority(GetCurrentThread()) == THREAD_PRIORITY_BELOW_NORMAL);
	IS(SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL));
	DWORD_PTR mask, all;
	IS(GetProcessAffinityMask(GetCurrentProcess(), &mask, &all) && mask);
	DWORD_PTR one = mask & ~(mask - 1), old = SetThreadAffinityMask(GetCurrentThread(), one);
	IS(old == mask && SetThreadAffinityMask(GetCurrentThread(), mask) == one);
}

static void memory_walk(void)
{
	MEMORY_BASIC_INFORMATION m;
	char *p = NULL;
	int n = 0;
	SYSTEM_INFO si;
	GetSystemInfo(&si);
	while (n < 20000 && VirtualQuery(p, &m, sizeof m)) { n++; if (!m.RegionSize) break; p = (char *)m.BaseAddress + m.RegionSize; }
	if (p <= (char *)si.lpMaximumApplicationAddress) printf("%d regions, end %p, last %p\n", n, p, si.lpMaximumApplicationAddress);
	IS(n > 10 && n < 20000 && GetLastError() == ERROR_INVALID_PARAMETER && p > (char *)si.lpMaximumApplicationAddress);
}

static void port(void)
{
	OVERLAPPED o = { 0 }, *po = NULL;
	OVERLAPPED_ENTRY en[4];
	DWORD n = 0;
	ULONG got = 0;
	ULONG_PTR key = 0;
	HANDLE f = CreateFileA("port.tmp", GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_FLAG_OVERLAPPED | FILE_FLAG_DELETE_ON_CLOSE, NULL);
	HANDLE p = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 0);
	IS(f != INVALID_HANDLE_VALUE && p && CreateIoCompletionPort(f, p, 0x1234, 0) == p);
	WriteFile(f, "abc", 3, NULL, &o);
	IS(GetQueuedCompletionStatus(p, &n, &key, &po, 5000) && n == 3 && key == 0x1234 && po == &o);
	IS(PostQueuedCompletionStatus(p, 7, 8, &o) && PostQueuedCompletionStatus(p, 9, 10, NULL));
	IS(GetQueuedCompletionStatusEx(p, en, 4, &got, 1000, FALSE) && got == 2);
	IS(en[0].dwNumberOfBytesTransferred == 7 && en[0].lpCompletionKey == 8 && en[0].lpOverlapped == &o && en[1].dwNumberOfBytesTransferred == 9 && en[1].lpCompletionKey == 10);
	NOT(GetQueuedCompletionStatusEx(p, en, 4, &got, 10, FALSE), WAIT_TIMEOUT);
	CloseHandle(f);
	CloseHandle(p);
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	AddVectoredExceptionHandler(1, handler);
	DWORD c = 0;
	HANDLE h = CreateThread(NULL, 0, chain, (void *)30, 0, NULL);
	IS(h && !WaitForSingleObject(h, 30000) && GetExitCodeThread(h, &c) && c == 31);
	CloseHandle(h);
	int n = 0;
	for (; n < 3000; n++) {
		h = CreateThread(NULL, 0, nothing, NULL, 0, NULL);
		if (!h) break;
		WaitForSingleObject(h, INFINITE);
		CloseHandle(h);
	}
	IS(n == 3000);
	registers();
	memory_walk();
	port();
	waiting();
	stopped();
	ended();
	return END("thread");
}
