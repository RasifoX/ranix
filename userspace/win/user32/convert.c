/* SPDX-License-Identifier: EUPL-1.2 */
/* convert.c: calling window procedures; messages that carry text, between ANSI and Unicode ones */
#include "user.h"

/* ---- procedures that remember their kind ------------------------------------------------------------- */

/*
 * GetWindowLongPtrA on a window whose procedure wants Unicode gives a number
 * that is no address: CallWindowProc knows what it stands for.
 */
#define PROCMARK 0xffff0000u
static struct { WNDPROC p; BOOL ansi; } procs[4096];
static int nprocs;

WNDPROC proc_handle(WNDPROC p, BOOL ansi)
{
	if (!p || (ULONG_PTR)p >> 16 == PROCMARK >> 16) return p;
	int i;
	user_lock();
	for (i = 0; i < nprocs && (procs[i].p != p || procs[i].ansi != ansi); i++) ;
	if (i == nprocs) { if (nprocs < COUNT(procs)) { procs[i].p = p; procs[i].ansi = ansi; nprocs++; } else i = -1; }
	user_unlock();
	return i < 0 ? p : (WNDPROC)(ULONG_PTR)(PROCMARK | i);
}
WNDPROC proc_resolve(WNDPROC p, BOOL *ansi)
{
	if ((ULONG_PTR)p >> 16 != PROCMARK >> 16) return p;
	int i = (ULONG_PTR)p & 0xffff;
	if (i >= nprocs) return p;
	*ansi = procs[i].ansi;
	return procs[i].p;
}

LRESULT call_proc(WNDPROC p, BOOL ansi, HWND h, UINT m, WPARAM w, LPARAM l) { UNUSED(ansi); return p(h, m, w, l); }

/* ---- text in messages ----------------------------------------------------------------------------------- */

static void *text_as(BOOL toansi, const void *s) { return !s ? NULL : toansi ? (void *)ansi_of(CP_ACP, s, -1) : (void *)wide_of(CP_ACP, s, -1); }

/* list boxes and combo boxes without strings of their own keep numbers where others keep text */
static BOOL has_strings(HWND h, BOOL combo)
{
	DWORD s = (DWORD)GetWindowLongW(h, GWL_STYLE);
	return combo ? !(s & (CBS_OWNERDRAWFIXED | CBS_OWNERDRAWVARIABLE)) || s & CBS_HASSTRINGS : !(s & (LBS_OWNERDRAWFIXED | LBS_OWNERDRAWVARIABLE)) || s & LBS_HASSTRINGS;
}

static WPARAM char_as(BOOL toansi, WPARAM w)
{
	/* the upper half is something else in some messages */
	if (toansi) {
		WCHAR c = LOWORD(w);
		char b[4] = { 0 };
		int n = WideCharToMultiByte(CP_ACP, 0, &c, 1, b, 4, NULL, NULL);
		return MAKEWPARAM(n == 2 ? (BYTE)b[0] << 8 | (BYTE)b[1] : (BYTE)b[0], HIWORD(w));
	}
	char b[2] = { (char)w, (char)(w >> 8) };
	WCHAR c = 0;
	if (w >> 8 & 0xff && IsDBCSLeadByteEx(CP_ACP, (BYTE)(w >> 8))) { char t[2] = { (char)(w >> 8), (char)w }; MultiByteToWideChar(CP_ACP, 0, t, 2, &c, 1); }
	else MultiByteToWideChar(CP_ACP, 0, b, 1, &c, 1);
	return MAKEWPARAM(c, HIWORD(w));
}

/* a buffer the receiver fills: size and answer count characters of the caller's kind */
static LRESULT get_text(WNDPROC p, BOOL toansi, HWND h, UINT m, WPARAM size, void *buf)
{
	if (!size || !buf) return 0;
	SIZE_T room = size * 3 + 2;
	AUTOFREE void *t = mem_get(room * 2);
	if (!t) return 0;
	LRESULT n = p(h, m, toansi ? room : size, (LPARAM)t);
	if (n < 0) return n;
	if (toansi) {
		((char *)t)[room - 1] = 0;
		int k = MultiByteToWideChar(CP_ACP, 0, t, -1, buf, (int)size);
		if (!k) { k = (int)size; ((WCHAR *)buf)[size - 1] = 0; }
		return k - 1;
	}
	int k = WideCharToMultiByte(CP_ACP, 0, t, -1, buf, (int)size, NULL, NULL);
	if (!k) { ((char *)buf)[size - 1] = 0; k = (int)size; }
	return k - 1;
}

static BYTE utf_pending;                        /* lead byte of a character that came in two WM_CHAR */

LRESULT send_proc(WNDPROC p, BOOL procansi, HWND h, UINT m, WPARAM w, LPARAM l, BOOL ansi)
{
	if (procansi == ansi) return p(h, m, w, l);
	BOOL toansi = procansi;
	switch (m) {
	case WM_SETTEXT: case WM_WININICHANGE: case WM_DEVMODECHANGE: case CB_DIR: case LB_DIR: case LB_ADDFILE: case EM_REPLACESEL: {
		AUTOFREE void *t = text_as(toansi, (void *)l);
		return p(h, m, w, (LPARAM)t);
	}
	case LB_ADDSTRING: case LB_INSERTSTRING: case LB_FINDSTRING: case LB_FINDSTRINGEXACT: case LB_SELECTSTRING:
	case CB_ADDSTRING: case CB_INSERTSTRING: case CB_FINDSTRING: case CB_FINDSTRINGEXACT: case CB_SELECTSTRING: {
		if (!has_strings(h, m < WM_USER && m >= CB_GETEDITSEL && m <= CB_MSGMAX)) return p(h, m, w, l);
		AUTOFREE void *t = text_as(toansi, (void *)l);
		return p(h, m, w, (LPARAM)t);
	}
	case WM_GETTEXT: case WM_ASKCBFORMATNAME: return get_text(p, toansi, h, m, w, (void *)l);
	case WM_GETTEXTLENGTH: {
		LRESULT n = p(h, m, w, l);
		if (n <= 0 || GetACP() == 1252 || toansi) return n;
		AUTOFREE WCHAR *t = mem_get((n + 1) * 2);
		if (!t) return n;
		p(h, WM_GETTEXT, n + 1, (LPARAM)t);
		return WideCharToMultiByte(CP_ACP, 0, t, -1, NULL, 0, NULL, NULL) - 1;
	}
	case LB_GETTEXT: case CB_GETLBTEXT: {
		if (!has_strings(h, m == CB_GETLBTEXT)) return p(h, m, w, l);
		LRESULT n = p(h, m == LB_GETTEXT ? LB_GETTEXTLEN : CB_GETLBTEXTLEN, w, 0);
		if (n < 0) return n;
		return get_text(p, toansi, h, m, (n + 1) * (toansi ? 1 : 3), (void *)l);
	}
	case EM_GETLINE: {
		WORD size = *(WORD *)l;
		AUTOFREE void *t = mem_get(size * 3 + 8);
		if (!t || !size) return 0;
		*(WORD *)t = toansi ? min(size * 3, 0xffff) : size;
		LRESULT n = p(h, m, w, (LPARAM)t);
		if (n <= 0) return n;
		if (toansi) return MultiByteToWideChar(CP_ACP, 0, t, (int)n, (WCHAR *)l, size);
		return WideCharToMultiByte(CP_ACP, 0, t, (int)n, (char *)l, size, NULL, NULL);
	}
	case WM_NCCREATE: case WM_CREATE: {
		CREATESTRUCTW c = *(CREATESTRUCTW *)l;
		AUTOFREE void *n = NULL, *k = NULL;
		if (toansi && c.lpszName && *(const WORD *)c.lpszName == 0xffff) return p(h, m, w, l);
		if (c.lpszName) c.lpszName = n = text_as(toansi, c.lpszName);
		if (!IS_INTRESOURCE(c.lpszClass)) c.lpszClass = k = text_as(toansi, c.lpszClass);
		LRESULT r = p(h, m, w, (LPARAM)&c);
		c.lpszName = ((CREATESTRUCTW *)l)->lpszName;
		c.lpszClass = ((CREATESTRUCTW *)l)->lpszClass;
		*(CREATESTRUCTW *)l = c;
		return r;
	}
	case WM_MDICREATE: {
		MDICREATESTRUCTW c = *(MDICREATESTRUCTW *)l;
		AUTOFREE void *n = NULL, *k = NULL;
		if (!IS_INTRESOURCE(c.szTitle)) c.szTitle = n = text_as(toansi, c.szTitle);
		if (!IS_INTRESOURCE(c.szClass)) c.szClass = k = text_as(toansi, c.szClass);
		return p(h, m, w, (LPARAM)&c);
	}
	case WM_CHAR: {
		WCHAR c = LOWORD(w);
		if (!toansi) {
			/* two bytes of one character come as two messages */
			if (!utf_pending && IsDBCSLeadByteEx(CP_ACP, (BYTE)w)) { utf_pending = (BYTE)w; return 0; }
			char b[2] = { (char)utf_pending, (char)w };
			MultiByteToWideChar(CP_ACP, 0, utf_pending ? b : b + 1, utf_pending ? 2 : 1, &c, 1);
			utf_pending = 0;
			return p(h, m, c, l);
		}
		char b[8];
		int n = WideCharToMultiByte(CP_ACP, 0, &c, 1, b, sizeof b, NULL, NULL);
		LRESULT r = 0;
		for (int i = 0; i < n; i++) r = p(h, m, (BYTE)b[i], l);
		return r;
	}
	case WM_DEADCHAR: case WM_SYSCHAR: case WM_SYSDEADCHAR: case EM_SETPASSWORDCHAR: case WM_IME_CHAR: case WM_MENUCHAR: case WM_CHARTOITEM: return p(h, m, char_as(toansi, w), l);
	}
	return p(h, m, w, l);
}

EXPORT LRESULT WINAPI CallWindowProcW(WNDPROC p, HWND h, UINT m, WPARAM w, LPARAM l)
{
	BOOL a = FALSE;
	if (!p) return 0;
	p = proc_resolve(p, &a);
	return send_proc(p, a, h, m, w, l, FALSE);
}
EXPORT LRESULT WINAPI CallWindowProcA(WNDPROC p, HWND h, UINT m, WPARAM w, LPARAM l)
{
	BOOL a = TRUE;
	if (!p) return 0;
	p = proc_resolve(p, &a);
	return send_proc(p, a, h, m, w, l, TRUE);
}
