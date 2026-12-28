/* SPDX-License-Identifier: EUPL-1.2 */
/* time.c: milliseconds, and timers that call back */
#include "mm.h"

static LONG64 freq, base;
static LONG64 count(void) { LARGE_INTEGER q; QueryPerformanceCounter(&q); return q.QuadPart; }
/* the same clock as GetTickCount, without its steps of 15 ms */
static ULONGLONG ms(void)
{
	if (!freq) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); base = (LONG64)GetTickCount64() - count() / (f.QuadPart / 1000); InterlockedExchange64(&freq, f.QuadPart); }
	return (ULONGLONG)(count() / (freq / 1000) + base);
}
EXPORT DWORD WINAPI timeGetTime(void) { return (DWORD)ms(); }
EXPORT MMRESULT WINAPI timeGetSystemTime(LPMMTIME t, UINT n) { if (!t || n < sizeof *t) return TIMERR_STRUCT; t->wType = TIME_MS; t->u.ms = (DWORD)ms(); return TIMERR_NOERROR; }
/* our clocks are always as fine as they can be */
EXPORT MMRESULT WINAPI timeBeginPeriod(UINT p) { return p ? TIMERR_NOERROR : TIMERR_NOCANDO; }
EXPORT MMRESULT WINAPI timeEndPeriod(UINT p) { return p ? TIMERR_NOERROR : TIMERR_NOCANDO; }
EXPORT MMRESULT WINAPI timeGetDevCaps(LPTIMECAPS c, UINT n) { if (!c || n < sizeof *c) return TIMERR_NOCANDO; c->wPeriodMin = 1; c->wPeriodMax = 1000000; return TIMERR_NOERROR; }

struct timer { UINT id; ULONGLONG due; UINT period; LPTIMECALLBACK fn; DWORD_PTR user; UINT flags; };
static struct { CRITICAL_SECTION lock; struct timer t[64]; HANDLE wake, done; DWORD tid; UINT next, now; } all = { .lock = { .DebugInfo = (void *)-1, .LockCount = -1 } };

static DWORD WINAPI clockwork(void *arg)
{
	UNUSED(arg);
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
	for (;;) {
		struct timer t, *k = NULL;
		ULONGLONG now = ms();
		EnterCriticalSection(&all.lock);
		all.now = 0;
		SetEvent(all.done);
		for (int i = 0; i < COUNT(all.t); i++) if (all.t[i].id && (!k || all.t[i].due < k->due)) k = &all.t[i];
		DWORD wait = !k ? INFINITE : k->due > now ? (DWORD)min(k->due - now, 60000) : 0;
		if (k && !wait) {
			t = *k;
			all.now = t.id;
			ResetEvent(all.done);
			/* a periodic one that is far behind does not catch up call by call */
			if (t.flags & TIME_PERIODIC) { k->due += t.period; if (k->due + 1000 < now) k->due = now + t.period; } else k->id = 0;
		}
		LeaveCriticalSection(&all.lock);
		if (wait) { WaitForSingleObject(all.wake, wait); continue; }
		if (t.flags & TIME_CALLBACK_EVENT_SET) SetEvent((HANDLE)t.fn);
		else if (t.flags & TIME_CALLBACK_EVENT_PULSE) PulseEvent((HANDLE)t.fn);
		else t.fn(t.id, 0, t.user, 0, 0);
	}
	return 0;
}
EXPORT MMRESULT WINAPI timeSetEvent(UINT delay, UINT res, LPTIMECALLBACK fn, DWORD_PTR user, UINT flags)
{
	MMRESULT id = 0;
	UNUSED(res);
	if (!fn || delay > 1000000 || (!delay && flags & TIME_PERIODIC)) return 0;
	EnterCriticalSection(&all.lock);
	if (!all.tid) {
		all.wake = CreateEventW(NULL, FALSE, FALSE, NULL);
		all.done = CreateEventW(NULL, TRUE, TRUE, NULL);
		HANDLE t = CreateThread(NULL, 0, clockwork, NULL, 0, &all.tid);
		if (t) CloseHandle(t);
	}
	for (int i = 0; i < COUNT(all.t) && all.tid; i++) if (!all.t[i].id) {
		all.next = all.next % 0xffffff + 1;
		id = all.next << 6 | (UINT)i;
		all.t[i] = (struct timer){ id, ms() + delay, delay, fn, user, flags };
		SetEvent(all.wake);
		break;
	}
	LeaveCriticalSection(&all.lock);
	return id;
}
EXPORT MMRESULT WINAPI timeKillEvent(UINT id)
{
	BOOL found = FALSE, wait = FALSE;
	EnterCriticalSection(&all.lock);
	struct timer *t = &all.t[id & 63];
	if (id && t->id == id) { wait = (t->flags & TIME_KILL_SYNCHRONOUS) != 0; t->id = 0; found = TRUE; }
	wait = wait && all.now == id && GetCurrentThreadId() != all.tid;
	LeaveCriticalSection(&all.lock);
	if (wait) WaitForSingleObject(all.done, INFINITE);
	return found ? TIMERR_NOERROR : MMSYSERR_INVALPARAM;
}
