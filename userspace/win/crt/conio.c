/* SPDX-License-Identifier: EUPL-1.2 */
/* conio.c: single keys from the console and text to it, past stdin and stdout */
#include "crt.h"

static HANDLE g_in, g_out;

static HANDLE con_in(void)
{
	if (!g_in) g_in = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
	return g_in;
}
static HANDLE con_out(void)
{
	if (!g_out) g_out = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
	return g_out;
}

/* ---- keys: a character, or 0 or 0xE0 and then the code of a special key --------------------------- */

static int g_back = -1, g_next = -1;            /* _ungetch, second half of a special key; under LOCK_CONIO */
static char g_bytes[8];                         /* rest of a character of several bytes, for _getch */
static int g_nbytes;

/* scan codes with an extended key: Home Up PgUp . Left . Right . End Down PgDn Ins Del, and those of the function keys: */
static int special(const KEY_EVENT_RECORD *k)   /* lead << 8 | code, or -1 */
{
	int s = k->wVirtualScanCode & 0xff;
	DWORD st = k->dwControlKeyState;
	BOOL ctrl = st & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED), alt = st & (LEFT_ALT_PRESSED | RIGHT_ALT_PRESSED), shift = st & SHIFT_PRESSED;
	if (s >= 59 && s <= 68) return s + (alt ? 45 : ctrl ? 35 : shift ? 25 : 0);                     /* F1 to F10 */
	if (s == 87 || s == 88) return 0xe000 | (s - 87 + (alt ? 139 : ctrl ? 137 : shift ? 135 : 133));  /* F11, F12 */
	static const BYTE ctrls[13] = { 119, 141, 134, 0, 115, 0, 116, 0, 117, 145, 118, 146, 147 };    /* 71 to 83 with Ctrl */
	static const BYTE alts[13] = { 151, 152, 153, 0, 155, 0, 157, 0, 159, 160, 161, 162, 163 };
	if (s < 71 || s > 83 || s == 74 || s == 76 || s == 78) return -1;
	int lead = st & ENHANCED_KEY ? 0xe000 : 0;
	return alt ? alts[s - 71] : lead | (ctrl ? ctrls[s - 71] : s);
}

/* waits (or not) for a key that gives something; takes everything in front of it away */
static BOOL key(int *out, BOOL wait)
{
	HANDLE h = con_in();
	INPUT_RECORD r;
	DWORD n;
	for (;;) {
		if (!wait && (!GetNumberOfConsoleInputEvents(h, &n) || !n)) return FALSE;
		if (!wait) {
			if (!PeekConsoleInputW(h, &r, 1, &n) || !n) return FALSE;
		} else if (!ReadConsoleInputW(h, &r, 1, &n) || !n) { *out = -1; return FALSE; }
		int c = -1;
		if (r.EventType == KEY_EVENT) {
			const KEY_EVENT_RECORD *k = &r.Event.KeyEvent;
			if (k->bKeyDown || (k->wVirtualKeyCode == VK_MENU && k->uChar.UnicodeChar)) c = k->uChar.UnicodeChar ? k->uChar.UnicodeChar : k->bKeyDown ? special(k) : -1;
			if (c >= 0 && !k->uChar.UnicodeChar) c |= 0x10000;
		}
		if (c >= 0) { *out = c; return TRUE; }
		if (!wait) ReadConsoleInputW(h, &r, 1, &n);
	}
}

static int get_key(void)                        /* UTF-16 unit, -1 at the end */
{
	int c;
	if (g_back >= 0) { c = g_back; g_back = -1; return c; }
	if (g_next >= 0) { c = g_next; g_next = -1; return c; }
	HANDLE h = con_in();
	DWORD mode;
	if (h == INVALID_HANDLE_VALUE || !GetConsoleMode(h, &mode)) return -1;
	SetConsoleMode(h, mode & ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT));
	BOOL ok = key(&c, TRUE);
	SetConsoleMode(h, mode);
	if (!ok) return -1;
	if (c & 0x10000) { g_next = c & 0xff; return c >> 8 & 0xff; }
	return c;
}

EXPORT WCHAR __cdecl _getwch_nolock(void) { int c = get_key(); return c < 0 ? WEOF_ : (WCHAR)c; }
EXPORT WCHAR __cdecl _getwch(void) { lock(LOCK_CONIO); WCHAR c = _getwch_nolock(); unlock(LOCK_CONIO); return c; }
EXPORT int __cdecl _getch_nolock(void)
{
	if (g_nbytes) { int c = (BYTE)g_bytes[0]; memmove(g_bytes, g_bytes + 1, --g_nbytes); return c; }
	int c = get_key();
	if (c < 0x80) return c;
	WCHAR w[2] = { (WCHAR)c };
	int nw = 1;
	if (c >= 0xd800 && c < 0xdc00) { w[1] = (WCHAR)get_key(); nw = 2; }
	g_nbytes = WideCharToMultiByte(GetConsoleCP(), 0, w, nw, g_bytes, sizeof g_bytes, NULL, NULL);
	return g_nbytes > 0 ? _getch_nolock() : '?';
}
EXPORT int __cdecl _getch(void) { lock(LOCK_CONIO); int c = _getch_nolock(); unlock(LOCK_CONIO); return c; }

EXPORT WCHAR __cdecl _putwch_nolock(WCHAR c) { DWORD n; return WriteConsoleW(con_out(), &c, 1, &n, NULL) && n ? c : WEOF_; }
EXPORT WCHAR __cdecl _putwch(WCHAR c) { lock(LOCK_CONIO); c = _putwch_nolock(c); unlock(LOCK_CONIO); return c; }
EXPORT int __cdecl _putch_nolock(int c)
{
	/* a character of several bytes comes in several calls */
	static char b[8];
	static int have;
	WCHAR w[2];
	DWORD n;
	UINT cp = GetConsoleOutputCP();
	b[have++] = (char)c;
	int k = MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS, b, have, w, 2);
	if (k <= 0) {
		BOOL more = cp == CP_UTF8 ? (BYTE)b[0] >= 0xc2 && (have < 2 || ((BYTE)b[0] >= 0xe0 && have < 3) || ((BYTE)b[0] >= 0xf0 && have < 4)) : have < 2 && IsDBCSLeadByteEx(cp, (BYTE)b[0]);
		if (more) return (BYTE)c;
		w[0] = 0xfffd;
		k = 1;
	}
	have = 0;
	return WriteConsoleW(con_out(), w, k, &n, NULL) && n ? (BYTE)c : EOF_;
}
EXPORT int __cdecl _putch(int c) { lock(LOCK_CONIO); c = _putch_nolock(c); unlock(LOCK_CONIO); return c; }
EXPORT int __cdecl _cputs(const char *s)
{
	NEED(s, -1);
	lock(LOCK_CONIO);
	int r = 0;
	while (*s && !r) r = _putch_nolock(*s++) == EOF_ ? -1 : 0;
	unlock(LOCK_CONIO);
	return r;
}
EXPORT int __cdecl _cputws(const WCHAR *s)
{
	DWORD n, len;
	NEED(s, -1);
	len = (DWORD)wcslen(s);
	return !len || (WriteConsoleW(con_out(), s, len, &n, NULL) && n == len) ? 0 : -1;
}

static void echo(int c) { if (c == '\r') { _putwch_nolock('\r'); _putwch_nolock('\n'); } else if (c >= 0) _putwch_nolock((WCHAR)c); }
EXPORT int __cdecl _getche_nolock(void) { BOOL half = g_next >= 0; int c = _getch_nolock(); if (!half && g_next < 0 && c >= 0) { if (c < 0x80) echo(c); else _putch_nolock(c); } return c; }
EXPORT int __cdecl _getche(void) { lock(LOCK_CONIO); int c = _getche_nolock(); unlock(LOCK_CONIO); return c; }
EXPORT WCHAR __cdecl _getwche_nolock(void) { BOOL half = g_next >= 0; int c = get_key(); if (!half && g_next < 0) echo(c); return c < 0 ? WEOF_ : (WCHAR)c; }
EXPORT WCHAR __cdecl _getwche(void) { lock(LOCK_CONIO); WCHAR c = _getwche_nolock(); unlock(LOCK_CONIO); return c; }

EXPORT int __cdecl _ungetch_nolock(int c) { if (c == EOF_ || g_back >= 0) return EOF_; g_back = c; return c; }
EXPORT int __cdecl _ungetch(int c) { lock(LOCK_CONIO); c = _ungetch_nolock(c); unlock(LOCK_CONIO); return c; }
EXPORT WCHAR __cdecl _ungetwch_nolock(WCHAR c) { return _ungetch_nolock(c == WEOF_ ? EOF_ : c) == EOF_ ? WEOF_ : c; }
EXPORT WCHAR __cdecl _ungetwch(WCHAR c) { lock(LOCK_CONIO); c = _ungetwch_nolock(c); unlock(LOCK_CONIO); return c; }

EXPORT int __cdecl _kbhit_nolock(void)
{
	int c;
	if (g_back >= 0 || g_next >= 0 || g_nbytes) return 1;
	HANDLE h = con_in();
	DWORD mode;
	if (h == INVALID_HANDLE_VALUE || !GetConsoleMode(h, &mode)) return 0;
	return key(&c, FALSE);
}
EXPORT int __cdecl _kbhit(void) { lock(LOCK_CONIO); int r = _kbhit_nolock(); unlock(LOCK_CONIO); return r; }

/* ---- whole lines ------------------------------------------------------------------------------------------------ */

EXPORT int __cdecl _cgetws_s(WCHAR *b, SIZE_T max, SIZE_T *n)
{
	DWORD got = 0;
	NEED(b && max && n, EINVAL);
	*b = 0;
	*n = 0;
	if (!ReadConsoleW(con_in(), b, (DWORD)max - 1, &got, NULL)) { dos_error(GetLastError()); return errno; }
	while (got && (b[got - 1] == '\n' || b[got - 1] == '\r')) got--;
	b[got] = 0;
	*n = got;
	return 0;
}
EXPORT int __cdecl _cgets_s(char *b, SIZE_T max, SIZE_T *n)
{
	SIZE_T wide;
	NEED(b && max && n, EINVAL);
	*b = 0;
	WCHAR *w = malloc(max * 2);
	if (!w) return errno = ENOMEM;
	int e = _cgetws_s(w, max, &wide);
	if (!e) {
		int k = WideCharToMultiByte(GetConsoleCP(), 0, w, -1, b, (int)max, NULL, NULL);
		*n = k > 0 ? k - 1 : 0;
	}
	free(w);
	return e;
}
/* the old form: b[0] says how much fits, b[1] gets the length, the text starts at b[2] */
EXPORT char *__cdecl _cgets(char *b) { SIZE_T n; NEED(b && b[0], NULL); if (_cgets_s(b + 2, (BYTE)b[0], &n)) return NULL; b[1] = (char)n; return b + 2; }
EXPORT WCHAR *__cdecl _cgetws(WCHAR *b) { SIZE_T n; NEED(b && b[0], NULL); if (_cgetws_s(b + 2, b[0], &n)) return NULL; b[1] = (WCHAR)n; return b + 2; }

/* ---- printf and scanf on the console ------------------------------------------------------------------------------- */

static int con_print(ULONG64 opt, const char *f, struct lcdata *l, va_list ap)
{
	char b[1024], *t = b;
	int n = format_narrow(b, sizeof b, NULL, opt | PF_STANDARD, f, l, ap);
	if (n < 0) return -1;
	if (n >= (int)sizeof b) {
		if (!(t = malloc(n + 1))) return -1;
		format_narrow(t, n + 1, NULL, opt | PF_STANDARD, f, l, ap);
	}
	if (_cputs(t)) n = -1;
	if (t != b) free(t);
	return n;
}
static int con_wprint(ULONG64 opt, const WCHAR *f, struct lcdata *l, va_list ap)
{
	WCHAR b[1024], *t = b;
	int n = format_wide(b, COUNT(b), NULL, opt | PF_STANDARD, f, l, ap);
	if (n < 0) return -1;
	if (n >= (int)COUNT(b)) {
		if (!(t = malloc((n + 1) * 2))) return -1;
		format_wide(t, n + 1, NULL, opt | PF_STANDARD, f, l, ap);
	}
	if (_cputws(t)) n = -1;
	if (t != b) free(t);
	return n;
}
EXPORT int __cdecl __conio_common_vcprintf(ULONG64 o, const char *f, locale_t_ l, va_list ap) { NEED(f, -1); return con_print(o, f, lc_of(l), ap); }
EXPORT int __cdecl __conio_common_vcprintf_s(ULONG64 o, const char *f, locale_t_ l, va_list ap) { NEED(f, -1); return con_print(o, f, lc_of(l), ap); }
EXPORT int __cdecl __conio_common_vcprintf_p(ULONG64 o, const char *f, locale_t_ l, va_list ap) { NEED(f, -1); return con_print(o | PF_POSITIONAL, f, lc_of(l), ap); }
EXPORT int __cdecl __conio_common_vcwprintf(ULONG64 o, const WCHAR *f, locale_t_ l, va_list ap) { NEED(f, -1); return con_wprint(o, f, lc_of(l), ap); }
EXPORT int __cdecl __conio_common_vcwprintf_s(ULONG64 o, const WCHAR *f, locale_t_ l, va_list ap) { NEED(f, -1); return con_wprint(o, f, lc_of(l), ap); }
EXPORT int __cdecl __conio_common_vcwprintf_p(ULONG64 o, const WCHAR *f, locale_t_ l, va_list ap) { NEED(f, -1); return con_wprint(o | PF_POSITIONAL, f, lc_of(l), ap); }
#ifdef MSVCRT
EXPORT int __cdecl _vcprintf(const char *f, va_list ap) { NEED(f, -1); return con_print(PF_DEFAULT, f, lc_now(), ap); }
EXPORT int __cdecl _vcwprintf(const WCHAR *f, va_list ap) { NEED(f, -1); return con_wprint(PF_DEFAULT, f, lc_now(), ap); }
EXPORT int __cdecl _cprintf(const char *f, ...) { va_list ap; va_start(ap, f); int r = _vcprintf(f, ap); va_end(ap); return r; }
EXPORT int __cdecl _cwprintf(const WCHAR *f, ...) { va_list ap; va_start(ap, f); int r = _vcwprintf(f, ap); va_end(ap); return r; }
#endif

/* a line, then the parser of sscanf: what is left of the line is lost, as the end of a call to _cscanf */
static int con_scan(ULONG64 opt, const char *f, struct lcdata *l, va_list ap)
{
	char b[512];
	SIZE_T n;
	NEED(f, -1);
	return _cgets_s(b, sizeof b, &n) ? EOF_ : scan_narrow(b, n, NULL, opt, f, l, ap);
}
static int con_wscan(ULONG64 opt, const WCHAR *f, struct lcdata *l, va_list ap)
{
	WCHAR b[512];
	SIZE_T n;
	NEED(f, -1);
	return _cgetws_s(b, COUNT(b), &n) ? EOF_ : scan_wide(b, n, NULL, opt, f, l, ap);
}
EXPORT int __cdecl __conio_common_vcscanf(ULONG64 o, const char *f, locale_t_ l, va_list ap) { return con_scan(o, f, lc_of(l), ap); }
EXPORT int __cdecl __conio_common_vcwscanf(ULONG64 o, const WCHAR *f, locale_t_ l, va_list ap) { return con_wscan(o, f, lc_of(l), ap); }
#ifdef MSVCRT
EXPORT int __cdecl _cscanf(const char *f, ...) { va_list ap; va_start(ap, f); int r = con_scan(0, f, lc_now(), ap); va_end(ap); return r; }
EXPORT int __cdecl _cwscanf(const WCHAR *f, ...) { va_list ap; va_start(ap, f); int r = con_wscan(SF_LEGACY_WIDE, f, lc_now(), ap); va_end(ap); return r; }
#endif
