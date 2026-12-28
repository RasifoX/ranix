/* SPDX-License-Identifier: EUPL-1.2 */
/* message.c: queues, posting, sending, timers and hooks */
#include "user.h"

#define QS_ANSWER 0x4000u               /* own bit: a message we sent was handled */

static struct queue *queues;
static struct hook *ghooks[WH_MAX - WH_MIN + 1];        /* for all threads */
static LONG hookdepth;
static struct hook *deadhooks;

/* it may be running at this moment, so its memory goes later, when no hook runs. `next` stays: the chain goes on from there */
static void hook_bury(struct hook *k) { k->dead = TRUE; k->grave = deadhooks; deadhooks = k; }
static LRESULT hook_run(struct hook *k, int code, WPARAM w, LPARAM l);

/* ---- queues ----------------------------------------------------------------------------------------------- */

struct queue *queue_get(void)
{
	struct queue *q = rx_teb()->RxTls[RXTLS_USER32];
	if (q) return q;
	q = mem_get(sizeof *q);
	if (!q) return NULL;
	q->in = mem_get(sizeof *q->in);
	q->ev = CreateEventW(NULL, FALSE, FALSE, NULL);
	if (!q->in || !q->ev) return NULL;
	q->in->refs = 1;
	q->tid = GetCurrentThreadId();
	q->postend = &q->post;
	q->sentend = &q->sent;
	q->hwend = &q->hw;
	q->dpictx = -1;
	user_lock();
	q->next = queues;
	queues = q;
	user_unlock();
	rx_teb()->RxTls[RXTLS_USER32] = q;
	return q;
}
struct queue *queue_of(DWORD tid)
{
	struct queue *q;
	for (q = queues; q && q->tid != tid; q = q->next) ;
	return q;
}

/* something for that thread arrived. Lock held */
void queue_wake(struct queue *q, DWORD bits)
{
	q->bits |= bits;
	if (q->want & bits) { q->want = 0; SetEvent(q->ev); }
}

void hw_free(struct hw *e) { mem_put(e->text); mem_put(e->raw); mem_put(e); }

void queue_end(struct queue *q)
{
	rx_teb()->RxTls[RXTLS_USER32] = q;
	wnd_thread_gone(q);
	clip_thread(q);
	user_lock();
	q->gone = TRUE;
	for (struct queue **p = &queues; *p; p = &(*p)->next) if (*p == q) { *p = q->next; break; }
	/* nobody waits for a thread that is gone */
	while (q->sent) {
		struct sent *s = q->sent;
		q->sent = s->next;
		if (s->from) { s->state = 3; queue_wake(s->from, QS_ANSWER); } else mem_put(s);
	}
	while (q->post) { struct post *p = q->post; q->post = p->next; mem_put(p); }
	while (q->hw) { struct hw *e = q->hw; q->hw = e->next; hw_free(e); }
	for (int i = 0; i < COUNT(q->hooks); i++) while (q->hooks[i]) { struct hook *k = q->hooks[i]; q->hooks[i] = k->next; hook_bury(k); }
	for (int i = 0; i < COUNT(ghooks); i++) for (struct hook **p = &ghooks[i]; *p;) if ((*p)->q == q) { struct hook *k = *p; *p = k->next; hook_bury(k); } else p = &(*p)->next;
	if (!--q->in->refs) mem_put(q->in);
	user_unlock();
	CloseHandle(q->ev);
	rx_teb()->RxTls[RXTLS_USER32] = NULL;
	mem_put(q);
}

/* ---- posting -------------------------------------------------------------------------------------------------- */

BOOL queue_post(struct queue *q, HWND h, UINT m, WPARAM w, LPARAM l)
{
	struct post *p = mem_raw(sizeof *p);
	if (!p) return fail(ERROR_NOT_ENOUGH_MEMORY);
	*p = (struct post){ NULL, { h, m, w, l, now(), pointer_now } };
	user_lock();
	*q->postend = p;
	q->postend = &p->next;
	queue_wake(q, QS_POSTMESSAGE | QS_ALLPOSTMESSAGE);
	user_unlock();
	return TRUE;
}

/* messages whose parameters point into the caller's memory cannot be posted */
static BOOL pointers(UINT m)
{
	switch (m) {
	case WM_CREATE: case WM_NCCREATE: case WM_SETTEXT: case WM_GETTEXT: case WM_GETMINMAXINFO: case WM_WINDOWPOSCHANGING: case WM_WINDOWPOSCHANGED: case WM_NCCALCSIZE: case WM_DRAWITEM:
	case WM_MEASUREITEM: case WM_DELETEITEM: case WM_COMPAREITEM: case WM_COPYDATA: case WM_NOTIFY: case WM_HELP: case WM_STYLECHANGING: case WM_STYLECHANGED: case WM_MDICREATE: return TRUE;
	}
	return FALSE;
}

static BOOL post(HWND h, UINT m, WPARAM w, LPARAM l, BOOL ansi)
{
	if (pointers(m)) return fail(ERROR_MESSAGE_SYNC_ONLY);
	if (ansi && (m == WM_CHAR || m == WM_SYSCHAR || m == WM_DEADCHAR || m == WM_SYSDEADCHAR || m == WM_IME_CHAR || m == WM_MENUCHAR || m == WM_CHARTOITEM || m == EM_SETPASSWORDCHAR)) {
		char b = (char)w;
		WCHAR c = 0;
		MultiByteToWideChar(CP_ACP, 0, &b, 1, &c, 1);
		w = MAKEWPARAM(c, HIWORD(w));
	}
	if (!h) { struct queue *q = queue_get(); return q && queue_post(q, NULL, m, w, l); }
	if (h == HWND_BROADCAST || h == HWND_TOPMOST) {
		user_lock();
		for (struct wnd *t = desktop->child; t; t = t->next) if (!(t->style & WS_CHILD)) queue_post(t->q, t->h, m, w, l);
		user_unlock();
		return TRUE;
	}
	struct wnd *t = wnd_get(h);
	if (!t) return FALSE;
	if (!t->q->tid) return TRUE;
	return queue_post(t->q, t->h, m, w, l);
}
EXPORT WINBOOL WINAPI PostMessageW(HWND h, UINT m, WPARAM w, LPARAM l) { return post(h, m, w, l, FALSE); }
EXPORT WINBOOL WINAPI PostMessageA(HWND h, UINT m, WPARAM w, LPARAM l) { return post(h, m, w, l, TRUE); }
static BOOL post_thread(DWORD tid, UINT m, WPARAM w, LPARAM l)
{
	if (tid == GetCurrentThreadId()) queue_get();
	user_lock();
	struct queue *q = queue_of(tid);
	BOOL ok = q && queue_post(q, NULL, m, w, l);
	user_unlock();
	return ok ? TRUE : fail(ERROR_INVALID_THREAD_ID);
}
EXPORT WINBOOL WINAPI PostThreadMessageW(DWORD tid, UINT m, WPARAM w, LPARAM l) { return post_thread(tid, m, w, l); }
EXPORT WINBOOL WINAPI PostThreadMessageA(DWORD tid, UINT m, WPARAM w, LPARAM l) { return post_thread(tid, m, w, l); }
EXPORT VOID WINAPI PostQuitMessage(int code)
{
	struct queue *q = queue_get();
	if (!q) return;
	user_lock();
	q->quit = TRUE;
	q->code = code;
	queue_wake(q, QS_POSTMESSAGE | QS_ALLPOSTMESSAGE);
	user_unlock();
}

/* ---- sending -------------------------------------------------------------------------------------------------------- */

LRESULT call_wnd(struct wnd *w, UINT m, WPARAM wp, LPARAM lp, BOOL ansi)
{
	if (m >= WM_RX_REMOTE) {
		switch (m) {
		case WM_RX_REMOTE: return remote_run(w, lp);
		case WM_RX_SHOW: return show_window(w, (int)wp);
		case WM_RX_ACTIVATE: set_active(w, (int)wp, (BOOL)lp); return 0;
		}
	}
	return send_proc(w->proc, w->ansi, w->h, m, wp, lp, ansi);
}

/* a message to a window of this thread, seen by the hooks */
static LRESULT send_here(struct wnd *w, UINT m, WPARAM wp, LPARAM lp, BOOL ansi, BOOL other)
{
	HWND h = w->h;
	if (hook_any(WH_CALLWNDPROC)) {
		CWPSTRUCT c = { lp, wp, m, h };
		hook_call(WH_CALLWNDPROC, HC_ACTION, !other, (LPARAM)&c, ansi);
		if (!wnd_peek(h)) return 0;
	}
	LRESULT r = call_wnd(w, m, wp, lp, ansi);
	if (hook_any(WH_CALLWNDPROCRET)) {
		CWPRETSTRUCT c = { r, lp, wp, m, h };
		hook_call(WH_CALLWNDPROCRET, HC_ACTION, !other, (LPARAM)&c, ansi);
	}
	return r;
}

void run_sent(struct queue *q)
{
	while (q->sent) {
		user_lock();
		struct sent *s = q->sent;
		if (!s) { user_unlock(); return; }
		q->sent = s->next;
		if (!q->sent) q->sentend = &q->sent;
		s->state = 1;
		user_unlock();
		if (s->notify) { s->cb(s->h, s->msg, s->cbdata, s->r); mem_put(s); continue; }
		struct sent *before = q->cur;
		struct wnd *w = wnd_peek(s->h);
		q->cur = s;
		LRESULT r = s->hook ? hook_run(s->hook, (int)s->msg, s->wp, s->lp) : w ? send_here(w, s->msg, s->wp, s->lp, s->ansi, TRUE) : 0;
		user_lock();
		if (q->cur == s) {
			/* not answered yet by ReplyMessage */
			if (s->from) { s->r = r; s->state = 2; queue_wake(s->from, QS_ANSWER); }
			else if (s->cb) {
				struct queue *to = queue_of((DWORD)(ULONG_PTR)s->to);
				if (to) { s->r = r; s->notify = TRUE; s->next = NULL; *to->sentend = s; to->sentend = &s->next; queue_wake(to, QS_SENDMESSAGE); } else mem_put(s);
			} else mem_put(s);
		}
		q->cur = before;
		user_unlock();
	}
}

/* sleeps until one of `bits` arrives, a handle is signalled or the time is up */
static DWORD sleep_for(struct queue *q, DWORD bits, DWORD ms, DWORD n, const HANDLE *hs, BOOL all, BOOL alert)
{
	HANDLE v[MAXIMUM_WAIT_OBJECTS];
	user_lock();
	if (q->bits & bits) { user_unlock(); return WAIT_OBJECT_0 + n; }
	q->want = bits;
	user_unlock();
	for (DWORD i = 0; i < n; i++) v[i] = hs[i];
	v[n] = q->ev;
	DWORD r = WaitForMultipleObjectsEx(n + 1, v, all, ms, alert);
	user_lock();
	if (!q->want) { if (r != WAIT_OBJECT_0 + n) ResetEvent(q->ev); }        /* woken in between: the news stays in q->bits */
	q->want = 0;
	user_unlock();
	return r;
}

/* to a window, or a hook, of another thread; waits for the answer */
static BOOL send_far(struct queue *to, HWND h, struct hook *hook, UINT m, WPARAM wp, LPARAM lp, BOOL ansi, UINT flags, UINT ms, LRESULT *res)
{
	struct queue *q = queue_get();
	struct sent *s = mem_get(sizeof *s);
	if (!s || !q) return fail(ERROR_NOT_ENOUGH_MEMORY);
	*s = (struct sent){ .from = q, .to = to, .h = h, .hook = hook, .msg = m, .wp = wp, .lp = lp, .ansi = ansi };
	user_lock();
	if (to->gone) { user_unlock(); mem_put(s); return fail(ERROR_INVALID_WINDOW_HANDLE); }
	*to->sentend = s;
	to->sentend = &s->next;
	queue_wake(to, QS_SENDMESSAGE);
	user_unlock();
	ULONGLONG end = GetTickCount64() + ms;
	for (;;) {
		/* others may send to us while we wait: two threads that send to each other must not stand still */
		if (!(flags & SMTO_BLOCK)) run_sent(q);
		user_lock();
		q->bits &= ~(QS_ANSWER | QS_SENDMESSAGE);
		int state = s->state;
		if (state >= 2) { user_unlock(); break; }
		if (q->sent && !(flags & SMTO_BLOCK)) { user_unlock(); continue; }
		user_unlock();
		DWORD left = INFINITE;
		if (ms) { ULONGLONG t = GetTickCount64(); left = t >= end ? 0 : (DWORD)(end - t); }
		if (!left || sleep_for(q, QS_ANSWER | (flags & SMTO_BLOCK ? 0 : QS_SENDMESSAGE), left, 0, NULL, FALSE, FALSE) == WAIT_TIMEOUT) {
			user_lock();
			state = s->state;
			if (state < 2) {
				/* the other side frees it */
				s->from = NULL;
				if (!state) { for (struct sent **p = &to->sent; *p; p = &(*p)->next) if (*p == s) { *p = s->next; if (!s->next) to->sentend = p; mem_put(s); break; } }
				user_unlock();
				SetLastError(ERROR_TIMEOUT);
				return FALSE;
			}
			user_unlock();
		}
	}
	BOOL ok = s->state == 2;
	*res = s->r;
	mem_put(s);
	return ok;
}

static LRESULT send_any(HWND h, UINT m, WPARAM wp, LPARAM lp, BOOL ansi)
{
	LRESULT r = 0;
	if (h == HWND_BROADCAST || h == HWND_TOPMOST) {
		HWND list[512];
		int n = 0;
		user_lock();
		for (struct wnd *t = desktop->child; t && n < COUNT(list); t = t->next) list[n++] = t->h;
		user_unlock();
		for (int i = 0; i < n; i++) if (wnd_peek(list[i])) send_any(list[i], m, wp, lp, ansi);
		return TRUE;
	}
	struct wnd *w = wnd_get(h);
	if (!w) return 0;
	if (!w->q->tid || w->q->tid == GetCurrentThreadId()) return send_here(w, m, wp, lp, ansi, FALSE);
	send_far(w->q, w->h, NULL, m, wp, lp, ansi, 0, 0, &r);
	return r;
}
EXPORT LRESULT WINAPI SendMessageW(HWND h, UINT m, WPARAM w, LPARAM l) { return send_any(h, m, w, l, FALSE); }
EXPORT LRESULT WINAPI SendMessageA(HWND h, UINT m, WPARAM w, LPARAM l) { return send_any(h, m, w, l, TRUE); }
LRESULT send(struct wnd *w, UINT m, WPARAM wp, LPARAM lp) { return send_any(w->h, m, wp, lp, FALSE); }

static LRESULT send_timeout(HWND h, UINT m, WPARAM wp, LPARAM lp, UINT flags, UINT ms, PDWORD_PTR res, BOOL ansi)
{
	LRESULT r = 0;
	if (h == HWND_BROADCAST) { r = 1; send_any(h, m, wp, lp, ansi); if (res) *res = 0; return 1; }
	struct wnd *w = wnd_get(h);
	if (!w) return 0;
	BOOL ok = TRUE;
	if (!w->q->tid || w->q->tid == GetCurrentThreadId()) r = send_here(w, m, wp, lp, ansi, FALSE); else ok = send_far(w->q, w->h, NULL, m, wp, lp, ansi, flags, ms ? ms : 1, &r);
	if (res) *res = r;
	return ok;
}
EXPORT LRESULT WINAPI SendMessageTimeoutW(HWND h, UINT m, WPARAM w, LPARAM l, UINT f, UINT ms, PDWORD_PTR r) { return send_timeout(h, m, w, l, f, ms, r, FALSE); }
EXPORT LRESULT WINAPI SendMessageTimeoutA(HWND h, UINT m, WPARAM w, LPARAM l, UINT f, UINT ms, PDWORD_PTR r) { return send_timeout(h, m, w, l, f, ms, r, TRUE); }

/* sent without waiting; with cb the answer comes back later */
static BOOL send_go(HWND h, UINT m, WPARAM wp, LPARAM lp, SENDASYNCPROC cb, ULONG_PTR data, BOOL ansi)
{
	struct wnd *w = h == HWND_BROADCAST ? NULL : wnd_get(h);
	if (h == HWND_BROADCAST) {
		HWND list[512];
		int n = 0;
		user_lock();
		for (struct wnd *t = desktop->child; t && n < COUNT(list); t = t->next) list[n++] = t->h;
		user_unlock();
		for (int i = 0; i < n; i++) send_go(list[i], m, wp, lp, cb, data, ansi);
		return TRUE;
	}
	if (!w) return FALSE;
	if (!w->q->tid || w->q->tid == GetCurrentThreadId()) {
		LRESULT r = send_here(w, m, wp, lp, ansi, FALSE);
		if (cb) cb(h, m, data, r);
		return TRUE;
	}
	if (pointers(m)) return fail(ERROR_MESSAGE_SYNC_ONLY);
	struct sent *s = mem_get(sizeof *s);
	if (!s) return FALSE;
	*s = (struct sent){ .to = cb ? (struct queue *)(ULONG_PTR)GetCurrentThreadId() : NULL, .h = w->h, .msg = m, .wp = wp, .lp = lp, .ansi = ansi, .cb = cb, .cbdata = data };
	user_lock();
	*w->q->sentend = s;
	w->q->sentend = &s->next;
	queue_wake(w->q, QS_SENDMESSAGE);
	user_unlock();
	return TRUE;
}
EXPORT WINBOOL WINAPI SendNotifyMessageW(HWND h, UINT m, WPARAM w, LPARAM l) { return send_go(h, m, w, l, NULL, 0, FALSE); }
EXPORT WINBOOL WINAPI SendNotifyMessageA(HWND h, UINT m, WPARAM w, LPARAM l) { return send_go(h, m, w, l, NULL, 0, TRUE); }
EXPORT WINBOOL WINAPI SendMessageCallbackW(HWND h, UINT m, WPARAM w, LPARAM l, SENDASYNCPROC cb, ULONG_PTR d) { return send_go(h, m, w, l, cb, d, FALSE); }
EXPORT WINBOOL WINAPI SendMessageCallbackA(HWND h, UINT m, WPARAM w, LPARAM l, SENDASYNCPROC cb, ULONG_PTR d) { return send_go(h, m, w, l, cb, d, TRUE); }
EXPORT LONG WINAPI BroadcastSystemMessageExW(DWORD f, LPDWORD who, UINT m, WPARAM w, LPARAM l, PBSMINFO i) { UNUSED(f); UNUSED(who); UNUSED(i); post(HWND_BROADCAST, m, w, l, FALSE); return 1; }
EXPORT LONG WINAPI BroadcastSystemMessageExA(DWORD f, LPDWORD who, UINT m, WPARAM w, LPARAM l, PBSMINFO i) { return BroadcastSystemMessageExW(f, who, m, w, l, i); }
EXPORT LONG WINAPI BroadcastSystemMessageW(DWORD f, LPDWORD who, UINT m, WPARAM w, LPARAM l) { return BroadcastSystemMessageExW(f, who, m, w, l, NULL); }
EXPORT LONG WINAPI BroadcastSystemMessageA(DWORD f, LPDWORD who, UINT m, WPARAM w, LPARAM l) { return BroadcastSystemMessageExW(f, who, m, w, l, NULL); }

EXPORT WINBOOL WINAPI ReplyMessage(LRESULT r)
{
	struct queue *q = queue_get();
	BOOL had = FALSE;
	user_lock();
	struct sent *s = q ? q->cur : NULL;
	if (s && s->from) { s->r = r; s->state = 2; queue_wake(s->from, QS_ANSWER); q->cur = NULL; had = TRUE; }
	user_unlock();
	return had;
}
EXPORT WINBOOL WINAPI InSendMessage(void) { struct queue *q = queue_get(); return q && q->cur != NULL; }
EXPORT DWORD WINAPI InSendMessageEx(LPVOID x) { struct queue *q = queue_get(); UNUSED(x); return !q || !q->cur ? ISMEX_NOSEND : q->cur->from ? ISMEX_SEND : q->cur->cb ? ISMEX_CALLBACK : ISMEX_NOTIFY; }

/* ---- timers --------------------------------------------------------------------------------------------------------------- */

static struct timer *timers;
static UINT_PTR nextid = 0x7fff;

UINT_PTR timer_set(HWND h, UINT_PTR id, UINT ms, TIMERPROC fn, BOOL sys)
{
	struct queue *q = queue_get();
	struct wnd *w = h ? wnd_get(h) : NULL;
	if (h && !w) return 0;
	if (w && w->q->tid) q = w->q;
	if (ms < USER_TIMER_MINIMUM) ms = USER_TIMER_MINIMUM;
	if (ms > USER_TIMER_MAXIMUM) ms = USER_TIMER_MAXIMUM;
	user_lock();
	struct timer *t = timers;
	/* the same number again: the running one starts anew */
	while (t && !(t->h == h && t->id == id && t->sys == sys && t->q == q)) t = t->next;
	if (!t || (!h && !id)) {
		t = mem_get(sizeof *t);
		if (!t) { user_unlock(); return 0; }
		if (!h) id = nextid-- & 0x7fff ? nextid + 1 : (nextid = 0x7ffe) + 1;
		*t = (struct timer){ .next = timers, .h = h, .id = id, .sys = sys, .q = q };
		timers = t;
	}
	t->proc = fn;
	t->period = ms;
	t->due = GetTickCount64() + ms;
	if (q->tid != GetCurrentThreadId()) queue_wake(q, QS_TIMER);
	user_unlock();
	return h ? (id ? id : 1) : id;
}
BOOL timer_kill(HWND h, UINT_PTR id, BOOL sys)
{
	BOOL found = FALSE;
	user_lock();
	for (struct timer **p = &timers; *p; p = &(*p)->next) if ((*p)->h == h && (*p)->id == id && (*p)->sys == sys) { struct timer *t = *p; *p = t->next; mem_put(t); found = TRUE; break; }
	user_unlock();
	return found;
}
void timer_kill_window(HWND h)
{
	user_lock();
	for (struct timer **p = &timers; *p;) if ((*p)->h == h) { struct timer *t = *p; *p = t->next; mem_put(t); } else p = &(*p)->next;
	user_unlock();
}
EXPORT UINT_PTR WINAPI SetTimer(HWND h, UINT_PTR id, UINT ms, TIMERPROC fn) { return timer_set(h, id, ms, fn, FALSE); }
EXPORT UINT_PTR WINAPI SetCoalescableTimer(HWND h, UINT_PTR id, UINT ms, TIMERPROC fn, ULONG slack) { UNUSED(slack); return timer_set(h, id, ms, fn, FALSE); }
EXPORT WINBOOL WINAPI KillTimer(HWND h, UINT_PTR id) { return timer_kill(h, id, FALSE); }
EXPORT UINT_PTR WINAPI SetSystemTimer(HWND h, UINT_PTR id, UINT ms, TIMERPROC fn) { return timer_set(h, id, ms, fn, TRUE); }
EXPORT WINBOOL WINAPI KillSystemTimer(HWND h, UINT_PTR id) { return timer_kill(h, id, TRUE); }

/* ms until the next one of this thread, INFINITE = none */
static DWORD timer_wait(struct queue *q)
{
	ULONGLONG t = GetTickCount64(), best = ~0ull;
	user_lock();
	for (const struct timer *i = timers; i; i = i->next) if (i->q == q && i->due < best) best = i->due;
	user_unlock();
	return best == ~0ull ? INFINITE : best <= t ? 0 : (DWORD)(best - t);
}

/* ---- hooks -------------------------------------------------------------------------------------------------------------------- */

BOOL hook_any(int id)
{
	if (ghooks[id - WH_MIN]) return TRUE;
	const struct queue *q = rx_teb()->RxTls[RXTLS_USER32];
	return q && q->hooks[id - WH_MIN];
}

/* the hook after k (NULL: the first), those of the thread before the global ones. Lock held */
static struct hook *hook_after(struct queue *q, int id, struct hook *k)
{
	struct hook *n = k ? k->next : q->hooks[id - WH_MIN];
	if (!n && (!k || k->tid)) n = ghooks[id - WH_MIN];
	while (n && n->dead) n = n->next;
	return n;
}
static LRESULT hook_run(struct hook *k, int code, WPARAM w, LPARAM l)
{
	struct queue *q = queue_get();
	struct hook *before = (struct hook *)rx_teb()->RxTls[RXTLS_USER32 + 16];
	LRESULT r = 0;
	InterlockedIncrement(&hookdepth);
	/* low-level hooks run in the thread that set them; one that does not answer in time is passed over */
	if ((k->id == WH_KEYBOARD_LL || k->id == WH_MOUSE_LL) && k->q != q) send_far(k->q, NULL, k, code, w, l, FALSE, 0, 300, &r);
	else {
		rx_teb()->RxTls[RXTLS_USER32 + 16] = k;
		r = k->proc(code, w, l);
		rx_teb()->RxTls[RXTLS_USER32 + 16] = before;
	}
	InterlockedDecrement(&hookdepth);
	return r;
}
LRESULT hook_call(int id, int code, WPARAM w, LPARAM l, BOOL ansi)
{
	struct queue *q = queue_get();
	UNUSED(ansi);
	user_lock();
	struct hook *k = q ? hook_after(q, id, NULL) : NULL;
	user_unlock();
	return k ? hook_run(k, code, w, l) : 0;
}

static HHOOK hook_set(int id, HOOKPROC p, HINSTANCE mod, DWORD tid, BOOL ansi)
{
	if (id < WH_MIN || id > WH_MAX || !p) { SetLastError(p ? ERROR_INVALID_HOOK_FILTER : ERROR_INVALID_FILTER_PROC); return NULL; }
	struct queue *q = queue_get(), *of = q;
	struct hook *k = mem_get(sizeof *k);
	if (!k || !q) return NULL;
	user_lock();
	if (!hookdepth) while (deadhooks) { struct hook *d = deadhooks; deadhooks = d->grave; mem_put(d); }
	if (tid && tid != q->tid) of = queue_of(tid);
	if (!of) { user_unlock(); mem_put(k); SetLastError(ERROR_INVALID_THREAD_ID); return NULL; }
	*k = (struct hook){ .id = id, .proc = p, .mod = mod, .tid = tid, .ansi = ansi, .q = tid ? of : q };
	k->h = (HHOOK)k;
	struct hook **at = tid ? &of->hooks[id - WH_MIN] : &ghooks[id - WH_MIN];
	k->next = *at;
	*at = k;
	user_unlock();
	return k->h;
}
EXPORT HHOOK WINAPI SetWindowsHookExW(int id, HOOKPROC p, HINSTANCE m, DWORD tid) { return hook_set(id, p, m, tid, FALSE); }
EXPORT HHOOK WINAPI SetWindowsHookExA(int id, HOOKPROC p, HINSTANCE m, DWORD tid) { return hook_set(id, p, m, tid, TRUE); }
EXPORT HHOOK WINAPI SetWindowsHookW(int id, HOOKPROC p) { return hook_set(id, p, NULL, GetCurrentThreadId(), FALSE); }
EXPORT HHOOK WINAPI SetWindowsHookA(int id, HOOKPROC p) { return hook_set(id, p, NULL, GetCurrentThreadId(), TRUE); }

static BOOL unhook(HHOOK h, HOOKPROC p, int id)
{
	BOOL found = FALSE;
	user_lock();
	for (struct queue *q = queues; q || !found; q = q->next) {
		for (int i = 0; i < COUNT(ghooks) && !found; i++)
			for (struct hook **a = q ? &q->hooks[i] : &ghooks[i]; *a; a = &(*a)->next) if (h ? *a == (struct hook *)h : (*a)->proc == p && (*a)->id == id) {
				struct hook *k = *a;
				*a = k->next;
				hook_bury(k);
				found = TRUE;
				break;
			}
		if (!q || found) break;
	}
	user_unlock();
	return found ? TRUE : fail(ERROR_INVALID_HOOK_HANDLE);
}
EXPORT WINBOOL WINAPI UnhookWindowsHookEx(HHOOK h) { return h && unhook(h, NULL, 0); }
EXPORT WINBOOL WINAPI UnhookWindowsHook(int id, HOOKPROC p) { return unhook(NULL, p, id); }
EXPORT LRESULT WINAPI CallNextHookEx(HHOOK h, int code, WPARAM w, LPARAM l)
{
	struct queue *q = queue_get();
	struct hook *k = (struct hook *)rx_teb()->RxTls[RXTLS_USER32 + 16];
	UNUSED(h);
	if (!k) return 0;
	user_lock();
	struct hook *n = hook_after(q, k->id, k);
	user_unlock();
	return n ? hook_run(n, code, w, l) : 0;
}
#undef DefHookProc
EXPORT LRESULT WINAPI DefHookProc(int code, WPARAM w, LPARAM l, HHOOK *h) { return CallNextHookEx(h ? *h : NULL, code, w, l); }
EXPORT WINBOOL WINAPI CallMsgFilterW(LPMSG m, int code) { return hook_call(WH_SYSMSGFILTER, code, 0, (LPARAM)m, FALSE) || hook_call(WH_MSGFILTER, code, 0, (LPARAM)m, FALSE); }
EXPORT WINBOOL WINAPI CallMsgFilterA(LPMSG m, int code) { return CallMsgFilterW(m, code); }
EXPORT WINBOOL WINAPI IsWindowsHookInstalled(int id) { return id >= WH_MIN && id <= WH_MAX && hook_any(id); }

/* ---- getting messages ------------------------------------------------------------------------------------------------------------- */

BOOL in_range(UINT m, UINT first, UINT last) { return (!first && !last) || (m >= first && m <= last); }
/* does a filter want messages for h? -1 = only those for the thread */
BOOL for_window(HWND filter, HWND h)
{
	if (!filter) return TRUE;
	if (filter == (HWND)-1 || filter == (HWND)1 || filter == HWND_BROADCAST) return !h;
	if (h == filter) return TRUE;
	const struct wnd *p = wnd_peek(filter), *w = wnd_peek(h);
	return p && w && is_child(p, w);
}

static BOOL take_posted(struct queue *q, MSG *m, HWND h, UINT first, UINT last, BOOL remove)
{
	BOOL found = FALSE;
	user_lock();
	for (struct post **p = &q->post; *p; p = &(*p)->next) {
		struct post *o = *p;
		if (!in_range(o->m.message, first, last) || !for_window(h, o->m.hwnd)) continue;
		*m = o->m;
		found = TRUE;
		if (remove) { *p = o->next; if (!o->next) q->postend = p; mem_put(o); }
		break;
	}
	if (!found && q->quit && in_range(WM_QUIT, first, last) && !q->post) {
		*m = (MSG){ NULL, WM_QUIT, q->code, 0, now(), pointer_now };
		if (remove) q->quit = FALSE;
		found = TRUE;
	}
	user_unlock();
	return found;
}

static BOOL take_timer(struct queue *q, MSG *m, HWND h, UINT first, UINT last, BOOL remove)
{
	ULONGLONG t = GetTickCount64();
	struct timer *best = NULL;
	if (!timers) return FALSE;
	user_lock();
	for (struct timer *i = timers; i; i = i->next)
		if (i->q == q && i->due <= t && in_range(i->sys ? WM_SYSTIMER : WM_TIMER, first, last) && for_window(h, i->h) && (!best || i->due < best->due)) best = i;
	if (best) {
		*m = (MSG){ best->h, best->sys ? WM_SYSTIMER : WM_TIMER, best->id, (LPARAM)best->proc, now(), pointer_now };
		/* a program that was busy gets one message, not all it missed */
		if (remove) { best->due += best->period; if (best->due <= t) best->due = t + best->period; }
	}
	user_unlock();
	return best != NULL;
}

BOOL peek(MSG *m, HWND h, UINT first, UINT last, UINT flags)
{
	struct queue *q = queue_get();
	BOOL remove = flags & PM_REMOVE;
	DWORD kinds = HIWORD(flags) ? HIWORD(flags) : QS_ALLINPUT;
	if (!q) return FALSE;
	for (;;) {
		run_sent(q);
		user_lock();
		q->bits &= ~(QS_ALLINPUT | QS_ALLPOSTMESSAGE);
		user_unlock();
		if (kinds & QS_POSTMESSAGE && take_posted(q, m, h, first, last, remove)) break;
		if (kinds & QS_INPUT) {
			/* raw events become messages only now: what they are depends on the focus of this moment */
			BOOL got = FALSE;
			struct hw *prev = NULL;
			for (;;) {
				user_lock();
				struct hw *e = prev ? prev->next : q->hw;
				user_unlock();
				if (!e) break;
				int r = hw_message(q, e, m, h, first, last, remove);
				if (r == 1) { got = TRUE; break; }              /* a message; the event is gone when it had to be */
				if (r == 2) { prev = e; continue; }             /* not for this filter: it stays */
				/* 0: used up without a message */
				if (q->sent) run_sent(q);
				if (kinds & QS_POSTMESSAGE && q->post && take_posted(q, m, h, first, last, remove)) { got = TRUE; break; }
			}
			if (got) break;
		}
		run_sent(q);
		if (kinds & QS_POSTMESSAGE && (q->post || q->quit) && take_posted(q, m, h, first, last, remove)) break;
		if (kinds & QS_PAINT && q->npaint && in_range(WM_PAINT, first, last)) {
			struct wnd *w = paint_next(q, h);
			if (w) { *m = (MSG){ w->h, WM_PAINT, 0, 0, now(), pointer_now }; break; }
		}
		if (kinds & QS_TIMER && take_timer(q, m, h, first, last, remove)) break;
		return FALSE;
	}
	q->time = m->time;
	q->pt = m->pt;
	if (hook_any(WH_GETMESSAGE)) hook_call(WH_GETMESSAGE, HC_ACTION, remove ? PM_REMOVE : PM_NOREMOVE, (LPARAM)m, FALSE);
	return TRUE;
}

EXPORT WINBOOL WINAPI PeekMessageW(LPMSG m, HWND h, UINT first, UINT last, UINT f)
{
	if (h && h != (HWND)-1 && !wnd_get(h)) return FALSE;
	if (peek(m, h, first, last, f)) return TRUE;
	struct queue *q = queue_get();
	if (q) { input_idle(q); present_thread(q); }
	return FALSE;
}
EXPORT WINBOOL WINAPI GetMessageW(LPMSG m, HWND h, UINT first, UINT last)
{
	struct queue *q = queue_get();
	if (!q || (h && h != (HWND)-1 && !wnd_get(h))) return -1;
	while (!peek(m, h, first, last, PM_REMOVE)) {
		input_idle(q);
		present_thread(q);
		sleep_for(q, QS_ALLINPUT | QS_ALLPOSTMESSAGE, timer_wait(q), 0, NULL, FALSE, FALSE);
	}
	return m->message != WM_QUIT;
}
/* what an ANSI program gets: characters in its code page */
static void narrow(MSG *m)
{
	if (m->message == WM_CHAR || m->message == WM_SYSCHAR || m->message == WM_DEADCHAR || m->message == WM_SYSDEADCHAR || m->message == WM_MENUCHAR) {
		WCHAR c = LOWORD(m->wParam);
		char b[4] = { 0 };
		if (c < 0x80) return;
		int n = WideCharToMultiByte(CP_ACP, 0, &c, 1, b, sizeof b, NULL, NULL);
		m->wParam = MAKEWPARAM((BYTE)b[0], HIWORD(m->wParam));
		if (n == 2) queue_post(queue_get(), m->hwnd, m->message, 0xdd00 | (BYTE)b[1], m->lParam);
	}
}
EXPORT WINBOOL WINAPI PeekMessageA(LPMSG m, HWND h, UINT first, UINT last, UINT f) { BOOL r = PeekMessageW(m, h, first, last, f); if (r) narrow(m); return r; }
EXPORT WINBOOL WINAPI GetMessageA(LPMSG m, HWND h, UINT first, UINT last) { BOOL r = GetMessageW(m, h, first, last); if (r > 0) narrow(m); return r; }

/* a wait inside of our own loops (menus, dragging): until anything arrives */
BOOL msg_loop_wait(void)
{
	struct queue *q = queue_get();
	input_idle(q);
	present_thread(q);
	sleep_for(q, QS_ALLINPUT | QS_ALLPOSTMESSAGE, timer_wait(q), 0, NULL, FALSE, FALSE);
	return TRUE;
}
EXPORT WINBOOL WINAPI WaitMessage(void)
{
	struct queue *q = queue_get();
	MSG m;
	if (!q) return FALSE;
	input_idle(q);
	present_thread(q);
	while (sleep_for(q, QS_ALLINPUT | QS_ALLPOSTMESSAGE, timer_wait(q), 0, NULL, FALSE, FALSE) == WAIT_TIMEOUT) if (take_timer(q, &m, NULL, 0, 0, FALSE)) break;
	return TRUE;
}

static DWORD msg_wait(DWORD n, const HANDLE *hs, DWORD ms, DWORD mask, DWORD flags)
{
	struct queue *q = queue_get();
	MSG m;
	if (!q || n >= MAXIMUM_WAIT_OBJECTS) { SetLastError(ERROR_INVALID_PARAMETER); return WAIT_FAILED; }
	input_idle(q);
	present_thread(q);
	DWORD bits = mask & (QS_ALLINPUT | QS_ALLPOSTMESSAGE);
	if (mask & QS_ALLPOSTMESSAGE) bits |= QS_POSTMESSAGE;
	if (flags & MWMO_INPUTAVAILABLE) {
		/* also what the program has seen already */
		user_lock();
		DWORD have = (q->post || q->quit ? QS_POSTMESSAGE : 0) | (q->hw ? QS_INPUT : 0) | (q->sent ? QS_SENDMESSAGE : 0) | (q->npaint ? QS_PAINT : 0);
		user_unlock();
		if (have & bits) return WAIT_OBJECT_0 + n;
	}
	ULONGLONG end = GetTickCount64() + ms;
	for (;;) {
		DWORD t = mask & QS_TIMER ? timer_wait(q) : INFINITE, left = INFINITE;
		if (ms != INFINITE) { ULONGLONG c = GetTickCount64(); left = c >= end ? 0 : (DWORD)(end - c); }
		DWORD r = sleep_for(q, bits, min(t, left), n, hs, flags & MWMO_WAITALL, flags & MWMO_ALERTABLE);
		if (r != WAIT_TIMEOUT) return r;
		if (t <= left && t != INFINITE && take_timer(q, &m, NULL, 0, 0, FALSE)) return WAIT_OBJECT_0 + n;
		if (ms != INFINITE && GetTickCount64() >= end) return WAIT_TIMEOUT;
	}
}
EXPORT DWORD WINAPI MsgWaitForMultipleObjectsEx(DWORD n, const HANDLE *h, DWORD ms, DWORD mask, DWORD f) { return msg_wait(n, h, ms, mask, f); }
EXPORT DWORD WINAPI MsgWaitForMultipleObjects(DWORD n, const HANDLE *h, WINBOOL all, DWORD ms, DWORD mask) { return msg_wait(n, h, ms, mask, all ? MWMO_WAITALL : 0); }

EXPORT DWORD WINAPI GetQueueStatus(UINT mask)
{
	struct queue *q = queue_get();
	if (!q) return 0;
	user_lock();
	DWORD have = (q->post || q->quit ? QS_POSTMESSAGE | QS_ALLPOSTMESSAGE : 0) | (q->sent ? QS_SENDMESSAGE : 0) | (q->npaint ? QS_PAINT : 0);
	for (const struct hw *e = q->hw; e; e = e->next) have |= e->kind == HW_KEY || e->kind == HW_TEXT ? QS_KEY : e->kind == HW_MOTION ? QS_MOUSEMOVE : e->kind == HW_RAW ? QS_RAWINPUT : e->kind == HW_HOTKEY ? QS_HOTKEY : QS_MOUSEBUTTON;
	DWORD new = q->bits & mask;
	q->bits &= ~mask;
	user_unlock();
	if (mask & QS_TIMER && timer_wait(q) == 0) { have |= QS_TIMER; new |= QS_TIMER; }
	return MAKELONG(new, have & mask);
}
EXPORT WINBOOL WINAPI GetInputState(void) { return HIWORD(GetQueueStatus(QS_KEY | QS_MOUSEBUTTON)) != 0; }

static LRESULT dispatch(const MSG *m, BOOL ansi)
{
	if ((m->message == WM_TIMER || m->message == WM_SYSTIMER) && m->lParam) {
		/* only a procedure that is still set: one that was taken away must not run */
		BOOL ok = FALSE;
		user_lock();
		for (const struct timer *t = timers; t && !ok; t = t->next) ok = t->h == m->hwnd && t->id == m->wParam && (LPARAM)t->proc == m->lParam;
		user_unlock();
		if (ok) ((TIMERPROC)m->lParam)(m->hwnd, WM_TIMER, m->wParam, GetTickCount());
		return 0;
	}
	if (!m->hwnd) return 0;
	struct wnd *w = wnd_get(m->hwnd);
	if (!w) return 0;
	if (w->q->tid && w->q->tid != GetCurrentThreadId()) { SetLastError(ERROR_MESSAGE_SYNC_ONLY); return 0; }
	LRESULT r = call_wnd(w, m->message, m->wParam, m->lParam, ansi);
	/* a program that does not paint in WM_PAINT would get it for ever, as on Windows; the frame at least is done */
	return r;
}
EXPORT LRESULT WINAPI DispatchMessageW(const MSG *m) { return dispatch(m, FALSE); }
EXPORT LRESULT WINAPI DispatchMessageA(const MSG *m) { return dispatch(m, TRUE); }

EXPORT DWORD WINAPI GetMessagePos(void) { const struct queue *q = queue_get(); return q ? MAKELONG(q->pt.x, q->pt.y) : 0; }
EXPORT LONG WINAPI GetMessageTime(void) { const struct queue *q = queue_get(); return q ? (LONG)q->time : 0; }
EXPORT LPARAM WINAPI GetMessageExtraInfo(void) { const struct queue *q = queue_get(); return q ? q->extra : 0; }
EXPORT LPARAM WINAPI SetMessageExtraInfo(LPARAM v) { struct queue *q = queue_get(); LPARAM o = q ? q->extra : 0; if (q) q->extra = v; return o; }
EXPORT WINBOOL WINAPI SetMessageQueue(int n) { UNUSED(n); return TRUE; }
EXPORT WINBOOL WINAPI ChangeWindowMessageFilter(UINT m, DWORD f) { UNUSED(m); UNUSED(f); return TRUE; }
EXPORT WINBOOL WINAPI ChangeWindowMessageFilterEx(HWND h, UINT m, DWORD f, PCHANGEFILTERSTRUCT s) { UNUSED(h); UNUSED(m); UNUSED(f); if (s) s->ExtStatus = 0; return TRUE; }
EXPORT DWORD WINAPI WaitForInputIdle(HANDLE p, DWORD ms) { UNUSED(ms); return WaitForSingleObject(p, 0) == WAIT_OBJECT_0 ? WAIT_FAILED : 0; }
EXPORT WINBOOL WINAPI IsGUIThread(WINBOOL make) { return make ? queue_get() != NULL : rx_teb()->RxTls[RXTLS_USER32] != NULL; }
EXPORT VOID WINAPI DisableProcessWindowsGhosting(void) { }

EXPORT WINBOOL WINAPI AttachThreadInput(DWORD from, DWORD to, WINBOOL on)
{
	BOOL ok = FALSE;
	if (from == to) return fail(ERROR_INVALID_PARAMETER);
	if (from == GetCurrentThreadId() || to == GetCurrentThreadId()) queue_get();
	struct input *own = on ? NULL : mem_get(sizeof *own);
	user_lock();
	struct queue *a = queue_of(from), *b = queue_of(to);
	if (a && b && on) {
		if (a->in != b->in) {
			struct input *o = a->in;
			if (!b->in->focus) b->in->focus = o->focus;
			if (!b->in->active) b->in->active = o->active;
			if (!b->in->capture) b->in->capture = o->capture;
			b->in->refs++;
			a->in = b->in;
			if (!--o->refs) mem_put(o);
		}
		ok = TRUE;
	} else if (a && b && a->in == b->in && own) {
		own->refs = 1;
		memcpy(own->keys, a->in->keys, sizeof own->keys);
		/* each keeps the windows that are its own */
		struct input *s = a->in;
		if (s->focus && s->focus->q == a) { own->focus = s->focus; s->focus = NULL; }
		if (s->active && s->active->q == a) { own->active = s->active; s->active = NULL; }
		if (s->capture && s->capture->q == a) { own->capture = s->capture; s->capture = NULL; }
		s->refs--;
		a->in = own;
		own = NULL;
		ok = TRUE;
	}
	user_unlock();
	mem_put(own);
	return ok ? TRUE : fail(ERROR_INVALID_PARAMETER);
}
