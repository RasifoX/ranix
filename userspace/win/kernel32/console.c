/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * console.c: the console is the terminal the program was started from. Output is
 * bytes and escape sequences, input comes from the tty, as whole lines or, for
 * programs that read key events, decoded from the byte stream of the terminal.
 *
 * Only handles in a small table are treated as console handles, so a read or
 * write of an ordinary file costs one comparison more.
 */
#include "k32.h"

enum { CON_IN = 1, CON_OUT = 2, CON_ALT = 4 };

static struct { HANDLE h; ULONG kind; } tab[32];
static volatile LONG ntab;                      /* entries used at any time, not entries in use */

static int fd = -1;                             /* the terminal itself, opened when it is needed */
static RTL_CRITICAL_SECTION in_lock, out_lock;

static DWORD mode_in, mode_out = ENABLE_PROCESSED_OUTPUT | ENABLE_WRAP_AT_EOL_OUTPUT;
static BOOL mode_known;
static WORD attr = 7;
static BOOL cursor_on = TRUE, alternate;
static DWORD cursor_size = 25;
static WCHAR title[1024];
static UINT cp_in, cp_out;

/* ---- handles ------------------------------------------------------------------------------ */

static ULONG kind_of(HANDLE h)
{
	for (LONG i = 0; i < ntab; i++) if (tab[i].h == h) return tab[i].kind;
	return 0;
}
static void remember(HANDLE h, ULONG kind)
{
	if (!h || kind_of(h)) return;
	for (;;) {
		LONG n = ntab;
		for (LONG i = 0; i < n; i++) if (!tab[i].h && !InterlockedCompareExchangePointer(&tab[i].h, h, NULL)) { tab[i].kind = kind; return; }
		if (n == COUNT(tab)) return;
		InterlockedCompareExchange(&ntab, n + 1, n);
	}
}
static BOOL is_tty(HANDLE h)
{
	FILE_FS_DEVICE_INFORMATION d;
	IO_STATUS_BLOCK io;
	return NT_SUCCESS(NtQueryVolumeInformationFile(h, &io, &d, sizeof d, FileFsDeviceInformation)) && d.DeviceType == FILE_DEVICE_CONSOLE_;
}

BOOL is_console(HANDLE h) { return ntab && kind_of(h); }

/* for the functions that only take console handles: also one that came from elsewhere */
static BOOL check(HANDLE h, ULONG want)
{
	switch ((DWORD)(ULONG_PTR)h) { case STD_INPUT_HANDLE: case STD_OUTPUT_HANDLE: case STD_ERROR_HANDLE: h = GetStdHandle((DWORD)(ULONG_PTR)h); }
	ULONG k = kind_of(h);
	if (!k && is_tty(h)) { k = CON_IN | CON_OUT; remember(h, k); }
	return k & want ? TRUE : fail(ERROR_INVALID_HANDLE);
}

void console_close(HANDLE h)
{
	for (LONG i = 0; i < ntab; i++) if (tab[i].h == h && h) {
		if (tab[i].kind & CON_ALT && alternate) SetConsoleActiveScreenBuffer(NULL);
		tab[i].h = NULL;
	}
}
void console_dup(HANDLE from, HANDLE to) { ULONG k = ntab ? kind_of(from) : 0; if (k) remember(to, k); }

void console_init(void)
{
	const RTL_USER_PROCESS_PARAMETERS *p = rx_peb()->ProcessParameters;
	InitializeCriticalSection(&in_lock);
	InitializeCriticalSection(&out_lock);
	if (p->StandardInput && is_tty(p->StandardInput)) remember(p->StandardInput, CON_IN);
	if (p->StandardOutput && is_tty(p->StandardOutput)) remember(p->StandardOutput, CON_OUT);
	if (p->StandardError && is_tty(p->StandardError)) remember(p->StandardError, CON_OUT);
	cp_in = cp_out = RtxCodePage(1);
}

HANDLE console_open(const WCHAR *name, DWORD access, const SECURITY_ATTRIBUTES *sa)
{
	UNICODE_STRING u;
	OBJECT_ATTRIBUTES oa;
	IO_STATUS_BLOCK io;
	HANDLE h;
	BOOL in = !_wcsicmp(name, L"CONIN$") || (!_wcsicmp(name, L"CON") && !(access & (GENERIC_WRITE | FILE_WRITE_DATA)));
	RtlInitUnicodeString(&u, L"\\??\\unix\\dev\\tty");
	InitializeObjectAttributes(&oa, &u, sa && sa->bInheritHandle ? OBJ_INHERIT : 0, NULL, NULL);
	NTSTATUS st = NtOpenFile(&h, GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE, &oa, &io, FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_SYNCHRONOUS_IO_NONALERT);
	if (!NT_SUCCESS(st)) { set_error(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE_VALUE; }
	remember(h, in ? CON_IN : CON_OUT);
	return h;
}

/* ---- the terminal ---------------------------------------------------------------------------- */

struct termios_ { ULONG iflag, oflag, cflag, lflag; BYTE line, cc[19]; };
#define TCGETS_ 0x5401
#define TCSETS_ 0x5402
#define TCFLSH_ 0x540b
#define TIOCGPGRP_ 0x540f
#define TIOCGWINSZ_ 0x5413
enum { L_ISIG = 1, L_ICANON = 2, L_ECHO = 8, L_ECHONL = 0100, L_IEXTEN = 0100000, I_ICRNL = 0400, I_INLCR = 0100, I_IGNCR = 0200, I_IXON = 02000 };

static BOOL tty_open(void)
{
	if (fd >= 0) return TRUE;
	LONG_PTR f = lx(2, (LONG_PTR)"/dev/tty", 02000002 /* O_RDWR | O_CLOEXEC */, 0, 0, 0, 0);
	/* no controlling terminal: one of the standard handles may still be a terminal */
	for (int i = 0; f < 0 && i < 3; i++) if (lx(16, i, TIOCGWINSZ_, (LONG_PTR)(USHORT[4]){ 0 }, 0, 0, 0) >= 0) f = i;
	if (f < 0) return fail(ERROR_INVALID_HANDLE);
	if (InterlockedCompareExchange((LONG *)&fd, f, -1) != -1 && f > 2) lx(3, f, 0, 0, 0, 0, 0);
	return TRUE;
}
static LONG_PTR ctl(ULONG code, void *arg) { return tty_open() ? lx(16, fd, code, (LONG_PTR)arg, 0, 0, 0) : -25; }

/* changing the terminal from the background would stop the program */
static BOOL foreground(void)
{
	int pg = 0;
	if (ctl(TIOCGPGRP_, &pg) < 0) return TRUE;
	return pg == (int)lx(121 /* getpgid */, 0, 0, 0, 0, 0, 0);
}

static void size(int *cols, int *rows)
{
	USHORT w[4] = { 0 };
	ctl(TIOCGWINSZ_, w);
	*cols = w[1] ? w[1] : 80;
	*rows = w[0] ? w[0] : 25;
}

static struct termios_ first;                   /* as we found it: put back at the end */
static enum { TTY_UNTOUCHED, TTY_LINES, TTY_KEYS } tty_state;

static void learn_mode(void)
{
	struct termios_ t;
	if (mode_known) return;
	mode_known = TRUE;
	mode_in = ENABLE_PROCESSED_INPUT | ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_MOUSE_INPUT | ENABLE_INSERT_MODE | ENABLE_QUICK_EDIT_MODE | ENABLE_EXTENDED_FLAGS | ENABLE_AUTO_POSITION;
	if (ctl(TCGETS_, &t) < 0) return;
	first = t;
	if (!(t.lflag & L_ICANON)) mode_in &= ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT);
	if (!(t.lflag & L_ECHO)) mode_in &= ~ENABLE_ECHO_INPUT;
	if (!(t.lflag & L_ISIG)) mode_in &= ~ENABLE_PROCESSED_INPUT;
}

/* keys: every byte as it is typed. Otherwise what the mode of the program says. */
static void tty_mode(BOOL keys)
{
	struct termios_ t;
	learn_mode();
	if ((keys ? TTY_KEYS : TTY_LINES) == tty_state || !foreground() || ctl(TCGETS_, &t) < 0) return;
	BOOL lines = !keys && mode_in & ENABLE_LINE_INPUT, echo = lines && mode_in & ENABLE_ECHO_INPUT;
	t.lflag &= ~(L_ISIG | L_ICANON | L_ECHO | L_ECHONL | L_IEXTEN);
	if (mode_in & ENABLE_PROCESSED_INPUT) t.lflag |= L_ISIG;
	if (lines) t.lflag |= L_ICANON | L_IEXTEN | (echo ? L_ECHO : 0);
	if (lines) t.iflag |= I_ICRNL; else t.iflag &= ~(I_ICRNL | I_INLCR | I_IGNCR | I_IXON);
	t.cc[6] = 1;
	t.cc[5] = 0;
	ctl(TCSETS_, &t);
	tty_state = keys ? TTY_KEYS : TTY_LINES;
}

static BOOL mouse_on;
static void raw_out(const char *s, SIZE_T n)
{
	if (!tty_open()) return;
	while (n) {
		LONG_PTR r = lx(1, fd, (LONG_PTR)s, n, 0, 0, 0);
		if (r == -4 || r == -11) continue;
		if (r <= 0) return;
		s += r;
		n -= r;
	}
}
static void out(const char *fmt, int a, int b) { char t[64]; int n = _snprintf(t, sizeof t, fmt, a, b); raw_out(t, n); }

/* a child gets the terminal the way the program set it, not our key mode; at the end it is as it was */
void console_yield(void) { if (tty_state == TTY_KEYS) tty_mode(FALSE); }
void console_end(void)
{
	if (mouse_on) raw_out("\x1b[?1002l\x1b[?1006l", 16);
	if (alternate) raw_out("\x1b[?1049l", 8);
	if (!cursor_on) raw_out("\x1b[?25h", 6);
	if (attr != 7) raw_out("\x1b[0m", 4);
	if (tty_state != TTY_UNTOUCHED && first.cflag && foreground()) ctl(TCSETS_, &first);
	tty_state = TTY_UNTOUCHED;
}

/* ---- output --------------------------------------------------------------------------------------- */

static BOOL write_all(HANDLE h, const char *s, SIZE_T n)
{
	IO_STATUS_BLOCK io;
	while (n) {
		NTSTATUS st = NtWriteFile(h, NULL, NULL, NULL, &io, s, n, NULL, NULL);
		if (st == STATUS_PENDING) { NtWaitForSingleObject(h, FALSE, NULL); st = io.Status; }
		if (!good(st)) return FALSE;
		if (!io.Information) break;
		s += io.Information;
		n -= io.Information;
	}
	return TRUE;
}

static BOOL write_wide(HANDLE h, const WCHAR *s, SIZE_T n)
{
	static WCHAR held;                      /* first half of a pair whose other half comes with the next call */
	char b[2048];
	BOOL ok = TRUE;
	while (n && ok) {
		WCHAR t[512];
		SIZE_T k = 0;
		EnterCriticalSection(&out_lock);
		if (held) { t[k++] = held; held = 0; }
		while (n && k < COUNT(t)) { t[k++] = *s++; n--; }
		if ((t[k - 1] & 0xfc00) == 0xd800) held = t[--k];
		LeaveCriticalSection(&out_lock);
		SIZE_T m = RtxFromWide(65001, t, k, b, sizeof b, NULL, FALSE, NULL);
		ok = write_all(h, b, m);
	}
	return ok;
}

BOOL console_write(HANDLE h, const void *buf, DWORD n, DWORD *got)
{
	BOOL ok;
	if (cp_out == 65001) ok = write_all(h, buf, n);
	else {
		SIZE_T k = RtxToWide(cp_out, buf, n, NULL, 0, NULL);
		WCHAR *w = mem_get(k * 2 + 2);
		RtxToWide(cp_out, buf, n, w, k, NULL);
		ok = write_wide(h, w, k);
		mem_put(w);
	}
	if (ok && got) *got = n;
	return ok;
}
EXPORT WINBOOL WINAPI WriteConsoleW(HANDLE h, const VOID *s, DWORD n, LPDWORD got, LPVOID x)
{
	(void)x;
	if (got) *got = 0;
	if (!check(h, CON_OUT)) return FALSE;
	if (!write_wide(h, s, n)) return FALSE;
	if (got) *got = n;
	return TRUE;
}
EXPORT WINBOOL WINAPI WriteConsoleA(HANDLE h, const VOID *s, DWORD n, LPDWORD got, LPVOID x)
{
	(void)x;
	if (got) *got = 0;
	return check(h, CON_OUT) && console_write(h, s, n, got);
}

/* ---- input --------------------------------------------------------------------------------------------- */

static BYTE raw[1024];                          /* typed, not decoded yet */
static ULONG nraw;
static INPUT_RECORD queue[256];
static ULONG qhead, qtail;
static int wake = -1;                           /* eventfd: the window changed, or WriteConsoleInput */
static volatile LONG resized;
static int last_cols, last_rows;

static ULONG qcount(void) { return qtail - qhead; }
static void qput(const INPUT_RECORD *r) { if (qcount() < COUNT(queue)) queue[qtail++ % COUNT(queue)] = *r; }

/* waits for typed bytes and takes them; FALSE after the time */
static BOOL fetch(int ms)
{
	struct { int fd; SHORT ev, rev; } p[2] = { { fd, 1, 0 }, { wake, 1, 0 } };
	ULONG64 v;
	if (nraw == sizeof raw) return TRUE;
	LONG_PTR r = lx(7 /* poll */, (LONG_PTR)p, wake >= 0 ? 2 : 1, ms, 0, 0, 0);
	if (r <= 0) return FALSE;
	if (wake >= 0 && p[1].rev) lx(0, wake, (LONG_PTR)&v, 8, 0, 0, 0);
	if (!p[0].rev) return FALSE;
	r = lx(0, fd, (LONG_PTR)(raw + nraw), sizeof raw - nraw, 0, 0, 0);
	if (r <= 0) return FALSE;
	nraw += r;
	return TRUE;
}
static void drop(ULONG n) { nraw -= n; memmove(raw, raw + n, nraw); }

/* set 1 scan codes of the keys programs ask for */
static WORD scan(WORD vk)
{
	static const BYTE letters[] = { 0x1e, 0x30, 0x2e, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32, 0x31, 0x18, 0x19, 0x10, 0x13, 0x1f, 0x14, 0x16, 0x2f, 0x11, 0x2d, 0x15, 0x2c };
	if (vk >= 'A' && vk <= 'Z') return letters[vk - 'A'];
	if (vk >= '1' && vk <= '9') return vk - '1' + 2;
	if (vk >= VK_F1 && vk <= VK_F10) return vk - VK_F1 + 0x3b;
	switch (vk) {
	case '0': return 0x0b; case VK_ESCAPE: return 1; case VK_BACK: return 0x0e; case VK_TAB: return 0x0f; case VK_RETURN: return 0x1c; case VK_SPACE: return 0x39;
	case VK_HOME: return 0x47; case VK_UP: return 0x48; case VK_PRIOR: return 0x49; case VK_LEFT: return 0x4b; case VK_RIGHT: return 0x4d; case VK_END: return 0x4f;
	case VK_DOWN: return 0x50; case VK_NEXT: return 0x51; case VK_INSERT: return 0x52; case VK_DELETE: return 0x53; case VK_F11: return 0x57; case VK_F12: return 0x58;
	case VK_OEM_MINUS: return 0x0c; case VK_OEM_PLUS: return 0x0d; case VK_OEM_4: return 0x1a; case VK_OEM_6: return 0x1b; case VK_OEM_1: return 0x27; case VK_OEM_7: return 0x28;
	case VK_OEM_3: return 0x29; case VK_OEM_5: return 0x2b; case VK_OEM_COMMA: return 0x33; case VK_OEM_PERIOD: return 0x34; case VK_OEM_2: return 0x35;
	case VK_SHIFT: return 0x2a; case VK_CONTROL: return 0x1d; case VK_MENU: return 0x38;
	}
	return 0;
}

static void key(WORD vk, WCHAR c, DWORD state)
{
	INPUT_RECORD r = { .EventType = KEY_EVENT };
	r.Event.KeyEvent.bKeyDown = TRUE;
	r.Event.KeyEvent.wRepeatCount = 1;
	r.Event.KeyEvent.wVirtualKeyCode = vk;
	r.Event.KeyEvent.wVirtualScanCode = scan(vk);
	r.Event.KeyEvent.uChar.UnicodeChar = c;
	r.Event.KeyEvent.dwControlKeyState = state;
	qput(&r);
	r.Event.KeyEvent.bKeyDown = FALSE;
	qput(&r);
}

/* a character as the key of a US keyboard that types it */
static void key_char(WCHAR c, DWORD state)
{
	static const char plain[] = "`-=[]\\;',./", shifted[] = "~_+{}|:\"<>?", digits[] = ")!@#$%^&*(";
	static const BYTE vks[] = { VK_OEM_3, VK_OEM_MINUS, VK_OEM_PLUS, VK_OEM_4, VK_OEM_6, VK_OEM_5, VK_OEM_1, VK_OEM_7, VK_OEM_COMMA, VK_OEM_PERIOD, VK_OEM_2 };
	const char *p;
	if (c >= 'a' && c <= 'z') key(c - 32, c, state);
	else if (c >= 'A' && c <= 'Z') key(c, c, state | SHIFT_PRESSED);
	else if (c >= '0' && c <= '9') key(c, c, state);
	else if (c == ' ') key(VK_SPACE, c, state);
	else if (c < 128 && c && (p = strchr(plain, c))) key(vks[p - plain], c, state);
	else if (c < 128 && c && (p = strchr(shifted, c))) key(vks[p - shifted], c, state | SHIFT_PRESSED);
	else if (c < 128 && c && (p = strchr(digits, c))) key('0' + (p - digits), c, state | SHIFT_PRESSED);
	else key(0, c, state);
}
static void key_ctrl(BYTE c, DWORD state)
{
	if (c == '\r' || c == '\n') key(VK_RETURN, c, state | (c == '\n' ? LEFT_CTRL_PRESSED : 0));
	else if (c == '\t') key(VK_TAB, '\t', state);
	else if (c == 127) key(VK_BACK, '\b', state);
	else if (c == 8) key(VK_BACK, 127, state | LEFT_CTRL_PRESSED);
	else if (c == 27) key(VK_ESCAPE, 27, state);
	else if (!c) key('2', 0, state | LEFT_CTRL_PRESSED | SHIFT_PRESSED);
	else if (c <= 26) key('A' + c - 1, c, state | LEFT_CTRL_PRESSED);
	else key(c == 28 ? VK_OEM_5 : c == 29 ? VK_OEM_6 : c == 30 ? '6' : VK_OEM_MINUS, c, state | LEFT_CTRL_PRESSED);
}

/* xterm: 1 + shift 1, alt 2, ctrl 4 */
static DWORD modifiers(int m) { m = m > 0 ? m - 1 : 0; return (m & 1 ? SHIFT_PRESSED : 0) | (m & 2 ? LEFT_ALT_PRESSED : 0) | (m & 4 ? LEFT_CTRL_PRESSED : 0); }

static WORD final_key(BYTE c)
{
	switch (c) {
	case 'A': return VK_UP; case 'B': return VK_DOWN; case 'C': return VK_RIGHT; case 'D': return VK_LEFT; case 'E': return VK_CLEAR; case 'F': return VK_END; case 'H': return VK_HOME;
	case 'P': return VK_F1; case 'Q': return VK_F2; case 'R': return VK_F3; case 'S': return VK_F4;
	}
	return 0;
}
static WORD tilde_key(int n)
{
	static const BYTE t[] = { 0, VK_HOME, VK_INSERT, VK_DELETE, VK_END, VK_PRIOR, VK_NEXT, VK_HOME, VK_END, 0, 0, VK_F1, VK_F2, VK_F3, VK_F4, VK_F5, 0, VK_F6, VK_F7, VK_F8, VK_F9, VK_F10, 0, VK_F11, VK_F12 };
	return n > 0 && n < (int)sizeof t ? t[n] : 0;
}

static void mouse(int b, int x, int y, BOOL down)
{
	static DWORD held, last;
	static int lx_, ly_;
	INPUT_RECORD r = { .EventType = MOUSE_EVENT };
	MOUSE_EVENT_RECORD *m = &r.Event.MouseEvent;
	DWORD bit = (b & 3) == 0 ? FROM_LEFT_1ST_BUTTON_PRESSED : (b & 3) == 1 ? FROM_LEFT_2ND_BUTTON_PRESSED : RIGHTMOST_BUTTON_PRESSED;
	m->dwMousePosition = (COORD){ x - 1, y - 1 };
	m->dwControlKeyState = (b & 4 ? SHIFT_PRESSED : 0) | (b & 8 ? LEFT_ALT_PRESSED : 0) | (b & 16 ? LEFT_CTRL_PRESSED : 0);
	if (b & 64) { m->dwEventFlags = MOUSE_WHEELED; m->dwButtonState = held | (b & 1 ? 0xff880000u : 0x00780000u); }
	else if (b & 32) { m->dwEventFlags = MOUSE_MOVED; m->dwButtonState = held; }
	else {
		held = down ? held | bit : held & ~bit;
		m->dwButtonState = held;
		DWORD now = GetTickCount();
		if (down && now - last < 500 && lx_ == x && ly_ == y) m->dwEventFlags = DOUBLE_CLICK;
		if (down) { last = now; lx_ = x; ly_ = y; }
	}
	qput(&r);
}

/* one key from raw[]; returns the bytes it used, 0 when more must come first, and `last` says that nothing more comes */
static ULONG decode(BOOL last)
{
	BYTE c = raw[0];
	if (!nraw) return 0;
	if (c != 27) {
		if (c < 32 || c == 127) { key_ctrl(c, 0); return 1; }
		if (c < 128) { key_char(c, 0); return 1; }
		ULONG n = c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : c >= 0xc0 ? 2 : 1;
		if (nraw < n && !last) return 0;
		if (nraw < n) n = nraw;
		WCHAR w[4];
		SIZE_T k = RtxToWide(65001, (char *)raw, n, w, COUNT(w), NULL);
		for (SIZE_T i = 0; i < k && k <= COUNT(w); i++) key_char(w[i], 0);
		return n;
	}
	if (nraw == 1) { if (!last) return 0; key(VK_ESCAPE, 27, 0); return 1; }
	if (raw[1] == 'O') {
		if (nraw < 3) { if (!last) return 0; key_char('O', LEFT_ALT_PRESSED); return 2; }
		WORD vk = final_key(raw[2]);
		if (vk) { key(vk, 0, 0); return 3; }
	} else if (raw[1] == '[') {
		int v[4] = { 0 }, n = 0;
		ULONG i = 2;
		BOOL sgr = FALSE;
		if (nraw > 3 && raw[2] == '[' && raw[3] >= 'A' && raw[3] <= 'E') { key(VK_F1 + raw[3] - 'A', 0, 0); return 4; }   /* Linux text console */
		if (i < nraw && raw[i] == '<') { sgr = TRUE; i++; }
		for (; i < nraw && ((raw[i] >= '0' && raw[i] <= '9') || raw[i] == ';' || raw[i] == '?'); i++) {
			if (raw[i] == ';') { if (n < 3) n++; }
			else if (raw[i] != '?') v[n] = v[n] * 10 + raw[i] - '0';
		}
		if (i == nraw) { if (!last) return 0; if (nraw == 2) key_char('[', LEFT_ALT_PRESSED); return nraw; }
		BYTE f = raw[i++];
		if (sgr) { if (f == 'M' || f == 'm') mouse(v[0], v[1], v[2], f == 'M'); }
		else if (f == 'Z') key(VK_TAB, '\t', SHIFT_PRESSED);
		else if (f == '~') { WORD vk = tilde_key(v[0]); if (vk) key(vk, 0, modifiers(v[1])); }
		else if (final_key(f)) key(final_key(f), 0, modifiers(v[1]));
		return i;                       /* anything else is an answer nobody waits for */
	}
	/* ESC and a key together: Alt */
	if (raw[1] < 32 || raw[1] == 127) key_ctrl(raw[1], LEFT_ALT_PRESSED);
	else if (raw[1] < 128) key_char(raw[1], LEFT_ALT_PRESSED);
	else { key(VK_ESCAPE, 27, 0); return 1; }
	return 2;
}

static void size_event(void)
{
	int c, r;
	if (!(mode_in & ENABLE_WINDOW_INPUT)) return;
	size(&c, &r);
	if (last_cols && (c != last_cols || r != last_rows)) {
		INPUT_RECORD e = { .EventType = WINDOW_BUFFER_SIZE_EVENT };
		e.Event.WindowBufferSizeEvent.dwSize = (COORD){ c, r };
		qput(&e);
	}
	last_cols = c;
	last_rows = r;
}

/* at least one event in the queue, or FALSE after the time (-1 = no limit) */
static BOOL fill(int ms)
{
	if (!tty_open()) return FALSE;
	tty_mode(TRUE);
	for (;;) {
		size_event();
		if (qcount()) return TRUE;
		if (!nraw && !fetch(ms)) { if (ms >= 0) { size_event(); return qcount() != 0; } continue; }
		ULONG n = decode(FALSE);
		if (!n) n = fetch(30) ? decode(FALSE) : decode(TRUE);
		if (n) drop(n);
		/* the rest of what was typed at once: a paste is one burst */
		while (n && nraw && qcount() < COUNT(queue) / 2) { n = decode(FALSE); if (n) drop(n); }
	}
}

/* the same record for A functions: the character in the input code page */
static void narrow(INPUT_RECORD *r)
{
	char c[4] = { 0 };
	if (r->EventType != KEY_EVENT) return;
	WCHAR w = r->Event.KeyEvent.uChar.UnicodeChar;
	RtxFromWide(cp_in, &w, 1, c, sizeof c, NULL, FALSE, NULL);
	r->Event.KeyEvent.uChar.UnicodeChar = 0;
	r->Event.KeyEvent.uChar.AsciiChar = c[0];
}

static BOOL take(HANDLE h, INPUT_RECORD *r, DWORD max, DWORD *got, int ms, BOOL remove)
{
	DWORD n = 0;
	*got = 0;
	if (!check(h, CON_IN)) return FALSE;
	EnterCriticalSection(&in_lock);
	if (fill(ms)) for (; n < max && n < qcount(); n++) r[n] = queue[(qhead + n) % COUNT(queue)];
	if (remove) qhead += n;
	LeaveCriticalSection(&in_lock);
	*got = n;
	return TRUE;
}
EXPORT WINBOOL WINAPI ReadConsoleInputW(HANDLE h, PINPUT_RECORD r, DWORD max, LPDWORD got) { return take(h, r, max, got, -1, TRUE); }
EXPORT WINBOOL WINAPI PeekConsoleInputW(HANDLE h, PINPUT_RECORD r, DWORD max, LPDWORD got) { return take(h, r, max, got, 0, FALSE); }
EXPORT WINBOOL WINAPI ReadConsoleInputA(HANDLE h, PINPUT_RECORD r, DWORD max, LPDWORD got) { if (!take(h, r, max, got, -1, TRUE)) return FALSE; for (DWORD i = 0; i < *got; i++) narrow(&r[i]); return TRUE; }
EXPORT WINBOOL WINAPI PeekConsoleInputA(HANDLE h, PINPUT_RECORD r, DWORD max, LPDWORD got) { if (!take(h, r, max, got, 0, FALSE)) return FALSE; for (DWORD i = 0; i < *got; i++) narrow(&r[i]); return TRUE; }
EXPORT WINBOOL WINAPI ReadConsoleInputExW(HANDLE h, PINPUT_RECORD r, DWORD max, LPDWORD got, USHORT flags) { return take(h, r, max, got, flags & 2 ? 0 : -1, !(flags & 1)); }
EXPORT WINBOOL WINAPI GetNumberOfConsoleInputEvents(HANDLE h, LPDWORD n)
{
	if (!check(h, CON_IN)) return FALSE;
	EnterCriticalSection(&in_lock);
	*n = fill(0) ? qcount() : 0;
	LeaveCriticalSection(&in_lock);
	return TRUE;
}
EXPORT WINBOOL WINAPI FlushConsoleInputBuffer(HANDLE h)
{
	if (!check(h, CON_IN)) return FALSE;
	EnterCriticalSection(&in_lock);
	nraw = 0;
	qhead = qtail;
	ctl(TCFLSH_, (void *)0);
	LeaveCriticalSection(&in_lock);
	return TRUE;
}
static void wake_open(void)
{
	if (wake >= 0) return;
	LONG_PTR f = lx(290 /* eventfd2 */, 0, 02004000, 0, 0, 0, 0);
	if (f >= 0 && InterlockedCompareExchange((LONG *)&wake, f, -1) != -1) lx(3, f, 0, 0, 0, 0, 0);
}
EXPORT WINBOOL WINAPI WriteConsoleInputW(HANDLE h, const INPUT_RECORD *r, DWORD n, LPDWORD done)
{
	static const ULONG64 one = 1;
	if (!check(h, CON_IN)) return FALSE;
	wake_open();
	/* the reader may be asleep with the lock: only the queue is touched here */
	for (DWORD i = 0; i < n; i++) qput(&r[i]);
	if (wake >= 0) lx(1, wake, (LONG_PTR)&one, 8, 0, 0, 0);
	*done = n;
	return TRUE;
}
EXPORT WINBOOL WINAPI WriteConsoleInputA(HANDLE h, const INPUT_RECORD *r, DWORD n, LPDWORD done)
{
	for (DWORD i = 0; i < n; i++) {
		INPUT_RECORD w = r[i];
		DWORD k;
		if (w.EventType == KEY_EVENT) { char c = r[i].Event.KeyEvent.uChar.AsciiChar; WCHAR u = 0; RtxToWide(cp_in, &c, 1, &u, 1, NULL); w.Event.KeyEvent.uChar.UnicodeChar = u; }
		if (!WriteConsoleInputW(h, &w, 1, &k)) return FALSE;
	}
	*done = n;
	return TRUE;
}

/* a wait for the input handle: events that are decoded already count, and typing must arrive key by key */
BOOL console_ready(HANDLE h)
{
	if (!(kind_of(h) & CON_IN)) return FALSE;
	if (qcount() || nraw) return TRUE;
	if (tty_open()) tty_mode(TRUE);
	return FALSE;
}

/* ---- text input ------------------------------------------------------------------------------------------------ */

static WCHAR text[4096];                        /* a line that was not read to its end */
static ULONG ntext, atext;

/* text from the terminal, into text[]; FALSE at the end of the input */
static BOOL refill(void)
{
	char b[2048];
	ULONG n = 0;
	BOOL lines = (learn_mode(), mode_in & ENABLE_LINE_INPUT);
	atext = ntext = 0;
	/* typed while keys were read */
	for (; qcount(); qhead++) {
		const KEY_EVENT_RECORD *k = &queue[qhead % COUNT(queue)].Event.KeyEvent;
		if (queue[qhead % COUNT(queue)].EventType == KEY_EVENT && k->bKeyDown && k->uChar.UnicodeChar) text[ntext++] = k->uChar.UnicodeChar;
	}
	tty_mode(FALSE);
	if (nraw) { n = nraw; memcpy(b, raw, n); nraw = 0; }
	if (ntext && !lines) return TRUE;
	for (;;) {
		if (!n || (lines && b[n - 1] != '\n')) {
			LONG_PTR r = lx(0, fd, (LONG_PTR)(b + n), sizeof b - n, 0, 0, 0);
			if (r == -4) continue;          /* a handler ran: Ctrl+C */
			if (r <= 0) { if (n || ntext) break; return FALSE; }
			n += r;
		}
		if (!lines || b[n - 1] == '\n' || n == sizeof b) break;
		if (n) break;
	}
	ULONG k = RtxToWide(65001, b, n, text + ntext, COUNT(text) - ntext - 2, NULL);
	ntext += k;
	if (lines && ntext && text[ntext - 1] == '\n') { text[ntext - 1] = '\r'; text[ntext++] = '\n'; }
	return TRUE;
}

static BOOL read_wide(HANDLE h, WCHAR *out, DWORD max, DWORD *got)
{
	DWORD n = 0;
	(void)h;
	*got = 0;
	if (!tty_open()) return FALSE;
	EnterCriticalSection(&in_lock);
	if (atext < ntext || refill()) while (n < max && atext < ntext) out[n++] = text[atext++];
	LeaveCriticalSection(&in_lock);
	*got = n;
	return TRUE;
}
EXPORT WINBOOL WINAPI ReadConsoleW(HANDLE h, LPVOID buf, DWORD n, LPDWORD got, LPVOID c) { (void)c; return check(h, CON_IN) && read_wide(h, buf, n, got); }

static char bytes[16];                          /* the rest of a character that did not fit */
static ULONG nbytes;
static BOOL read_narrow(HANDLE h, char *out, DWORD max, DWORD *got)
{
	DWORD n = 0, k;
	WCHAR w;
	if (got) *got = 0;
	while (n < max && nbytes) { out[n++] = bytes[0]; memmove(bytes, bytes + 1, --nbytes); }
	while (n < max) {
		if (n && atext == ntext) break;
		WCHAR pair[2];
		if (!read_wide(h, &w, 1, &k)) return FALSE;
		if (!k) break;
		if (w == 26 && !n && mode_in & ENABLE_PROCESSED_INPUT && mode_in & ENABLE_LINE_INPUT) { atext = ntext; break; }   /* Ctrl+Z at the start of a line */
		pair[0] = w;
		ULONG m = 1;
		if ((w & 0xfc00) == 0xd800 && atext < ntext) { read_wide(h, &pair[1], 1, &k); m += k; }
		nbytes = RtxFromWide(cp_in, pair, m, bytes, sizeof bytes, NULL, FALSE, NULL);
		while (n < max && nbytes) { out[n++] = bytes[0]; memmove(bytes, bytes + 1, --nbytes); }
	}
	if (got) *got = n;
	return TRUE;
}
BOOL console_read(HANDLE h, void *buf, DWORD n, DWORD *got) { return read_narrow(h, buf, n, got); }
EXPORT WINBOOL WINAPI ReadConsoleA(HANDLE h, LPVOID buf, DWORD n, LPDWORD got, LPVOID c) { (void)c; return check(h, CON_IN) && read_narrow(h, buf, n, got); }

/* ---- modes ----------------------------------------------------------------------------------------------------------- */

static void on_signal(void);
EXPORT WINBOOL WINAPI GetConsoleMode(HANDLE h, LPDWORD mode)
{
	if (!check(h, CON_IN | CON_OUT)) return FALSE;
	if (kind_of(h) & CON_OUT && !(kind_of(h) & CON_IN && h == GetStdHandle(STD_INPUT_HANDLE))) { *mode = mode_out; return TRUE; }
	learn_mode();
	*mode = mode_in;
	return TRUE;
}
EXPORT WINBOOL WINAPI SetConsoleMode(HANDLE h, DWORD mode)
{
	if (!check(h, CON_IN | CON_OUT)) return FALSE;
	if (kind_of(h) & CON_OUT && !(kind_of(h) & CON_IN && h == GetStdHandle(STD_INPUT_HANDLE))) { mode_out = mode; return TRUE; }
	learn_mode();
	if (mode & ENABLE_ECHO_INPUT && !(mode & ENABLE_LINE_INPUT)) return fail(ERROR_INVALID_PARAMETER);
	BOOL want = mode & ENABLE_MOUSE_INPUT && !(mode & ENABLE_QUICK_EDIT_MODE) && mode & ENABLE_EXTENDED_FLAGS;
	if (want != mouse_on) { raw_out(want ? "\x1b[?1002h\x1b[?1006h" : "\x1b[?1002l\x1b[?1006l", 16); mouse_on = want; }
	if (mode == mode_in) return TRUE;
	mode_in = mode;
	if (mode & ENABLE_WINDOW_INPUT) { wake_open(); on_signal(); if (!last_cols) size(&last_cols, &last_rows); }
	BOOL keys = tty_state == TTY_KEYS;
	tty_state = TTY_UNTOUCHED;
	tty_mode(keys);
	return TRUE;
}

EXPORT UINT WINAPI GetConsoleCP(void) { return ntab ? cp_in : 0; }
EXPORT UINT WINAPI GetConsoleOutputCP(void) { return ntab ? cp_out : 0; }
static BOOL set_page(UINT *which, ULONG cp)
{
	if (!ntab) return fail(ERROR_INVALID_HANDLE);
	if (!RtxCodePageInfo(cp, &cp, NULL)) return fail(ERROR_INVALID_PARAMETER);
	*which = cp;
	return TRUE;
}
EXPORT WINBOOL WINAPI SetConsoleCP(UINT cp) { return set_page(&cp_in, cp); }
EXPORT WINBOOL WINAPI SetConsoleOutputCP(UINT cp) { return set_page(&cp_out, cp); }

/* ---- the screen --------------------------------------------------------------------------------------------------------- */

/* asks the terminal where the cursor is; what was typed meanwhile stays in raw[] */
static BOOL where(int *x, int *y)
{
	static BOOL dumb;
	*x = *y = 0;
	if (dumb || !tty_open() || !foreground()) return FALSE;
	EnterCriticalSection(&in_lock);
	BOOL keys = tty_state == TTY_KEYS, ok = FALSE;
	tty_mode(TRUE);
	raw_out("\x1b[6n", 4);
	ULONG64 end = GetTickCount64() + 1000;
	do {
		for (ULONG i = 0; i + 5 < nraw && !ok; i++) {
			if (raw[i] != 27 || raw[i + 1] != '[') continue;
			ULONG j = i + 2;
			int a = 0, b = 0;
			while (j < nraw && raw[j] >= '0' && raw[j] <= '9') a = a * 10 + raw[j++] - '0';
			if (j == nraw || raw[j] != ';') continue;
			for (j++; j < nraw && raw[j] >= '0' && raw[j] <= '9'; j++) b = b * 10 + raw[j] - '0';
			if (j == nraw || raw[j] != 'R') continue;
			*y = a - 1; *x = b - 1;
			nraw -= j + 1 - i;
			memmove(raw + i, raw + j + 1, nraw - i);
			ok = TRUE;
		}
	} while (!ok && nraw < sizeof raw && (fetch(200) || GetTickCount64() < end));
	if (!ok) dumb = TRUE;
	if (!keys && !(mode_in & ENABLE_LINE_INPUT && nraw)) tty_mode(FALSE);
	LeaveCriticalSection(&in_lock);
	return ok;
}

EXPORT WINBOOL WINAPI GetConsoleScreenBufferInfo(HANDLE h, PCONSOLE_SCREEN_BUFFER_INFO i)
{
	int c, r, x, y;
	if (!check(h, CON_OUT)) return FALSE;
	size(&c, &r);
	where(&x, &y);
	i->dwSize = (COORD){ c, r };
	i->dwCursorPosition = (COORD){ x < c ? x : c - 1, y < r ? y : r - 1 };
	i->wAttributes = attr;
	i->srWindow = (SMALL_RECT){ 0, 0, c - 1, r - 1 };
	i->dwMaximumWindowSize = (COORD){ c, r };
	return TRUE;
}
static const COLORREF colors[16] = { 0x000000, 0x800000, 0x008000, 0x808000, 0x000080, 0x800080, 0x008080, 0xc0c0c0, 0x808080, 0xff0000, 0x00ff00, 0xffff00, 0x0000ff, 0xff00ff, 0x00ffff, 0xffffff };
EXPORT WINBOOL WINAPI GetConsoleScreenBufferInfoEx(HANDLE h, PCONSOLE_SCREEN_BUFFER_INFOEX i)
{
	CONSOLE_SCREEN_BUFFER_INFO b;
	if (i->cbSize != sizeof *i) return fail(ERROR_INVALID_PARAMETER);
	if (!GetConsoleScreenBufferInfo(h, &b)) return FALSE;
	i->dwSize = b.dwSize; i->dwCursorPosition = b.dwCursorPosition; i->wAttributes = b.wAttributes; i->srWindow = b.srWindow; i->dwMaximumWindowSize = b.dwMaximumWindowSize;
	i->wPopupAttributes = 0xf5;
	i->bFullscreenSupported = FALSE;
	memcpy(i->ColorTable, colors, sizeof colors);
	return TRUE;
}
EXPORT WINBOOL WINAPI SetConsoleScreenBufferInfoEx(HANDLE h, PCONSOLE_SCREEN_BUFFER_INFOEX i) { return check(h, CON_OUT) && SetConsoleTextAttribute(h, i->wAttributes); }

EXPORT WINBOOL WINAPI SetConsoleCursorPosition(HANDLE h, COORD p) { if (!check(h, CON_OUT)) return FALSE; if (p.X < 0 || p.Y < 0) return fail(ERROR_INVALID_PARAMETER); out("\x1b[%d;%dH", p.Y + 1, p.X + 1); return TRUE; }

/* the sequence for an attribute, into b */
static int sgr(WORD a, char *b, SIZE_T max)
{
	static const BYTE map[8] = { 0, 4, 2, 6, 1, 5, 3, 7 };
	int f = map[a & 7], g = map[a >> 4 & 7];
	int n = _snprintf(b, max, "\x1b[0");
	if ((a & 15) != 7) n += _snprintf(b + n, max - n, ";%d", (a & 8 ? 90 : 30) + f);
	if (a & 0xf0) n += _snprintf(b + n, max - n, ";%d", (a & 128 ? 100 : 40) + g);
	if (a & COMMON_LVB_REVERSE_VIDEO) n += _snprintf(b + n, max - n, ";7");
	if (a & COMMON_LVB_UNDERSCORE) n += _snprintf(b + n, max - n, ";4");
	return n + _snprintf(b + n, max - n, "m");
}
EXPORT WINBOOL WINAPI SetConsoleTextAttribute(HANDLE h, WORD a)
{
	char b[64];
	if (!check(h, CON_OUT)) return FALSE;
	attr = a;
	raw_out(b, sgr(a, b, sizeof b));
	return TRUE;
}
EXPORT WINBOOL WINAPI GetConsoleCursorInfo(HANDLE h, PCONSOLE_CURSOR_INFO i) { if (!check(h, CON_OUT)) return FALSE; i->bVisible = cursor_on; i->dwSize = cursor_size; return TRUE; }
EXPORT WINBOOL WINAPI SetConsoleCursorInfo(HANDLE h, const CONSOLE_CURSOR_INFO *i)
{
	if (!check(h, CON_OUT)) return FALSE;
	if (!i->dwSize || i->dwSize > 100) return fail(ERROR_INVALID_PARAMETER);
	cursor_size = i->dwSize;
	if (!!i->bVisible != cursor_on) { cursor_on = !!i->bVisible; raw_out(cursor_on ? "\x1b[?25h" : "\x1b[?25l", 6); }
	return TRUE;
}

/* n cells from a position on, with the cursor back where it was. ch 0 = keep nothing, blanks */
static void fill_cells(COORD at, DWORD n, WCHAR ch, WORD a)
{
	char b[256];
	int c, r;
	size(&c, &r);
	if (at.X >= c || at.Y >= r || at.X < 0 || at.Y < 0) return;
	DWORD room = (r - at.Y) * c - at.X;
	if (n > room) n = room;
	EnterCriticalSection(&out_lock);
	int k = _snprintf(b, sizeof b, "\x1b" "7");
	k += sgr(a, b + k, sizeof b - k);
	k += _snprintf(b + k, sizeof b - k, "\x1b[%d;%dH", at.Y + 1, at.X + 1);
	if (ch == ' ' || !ch) {
		if (n == room) { k += _snprintf(b + k, sizeof b - k, at.X || at.Y ? "\x1b[J" : "\x1b[2J"); n = 0; }
		else if (n >= (DWORD)(c - at.X)) { k += _snprintf(b + k, sizeof b - k, "\x1b[K"); n -= c - at.X; at.Y++; at.X = 0;
			raw_out(b, k);
			for (; n >= (DWORD)c; n -= c, at.Y++) out("\x1b[%d;%dH\x1b[K", at.Y + 1, 1);
			k = _snprintf(b, sizeof b, "\x1b[%d;%dH", at.Y + 1, 1); }
	}
	raw_out(b, k);
	char u[4];
	WCHAR w = ch ? ch : ' ';
	SIZE_T m = RtxFromWide(65001, &w, 1, u, sizeof u, NULL, FALSE, NULL);
	for (k = 0; n; n--) { if (k + m > sizeof b) { raw_out(b, k); k = 0; } memcpy(b + k, u, m); k += m; }
	raw_out(b, k);
	k = sgr(attr, b, sizeof b);
	k += _snprintf(b + k, sizeof b - k, "\x1b" "8");
	raw_out(b, k);
	LeaveCriticalSection(&out_lock);
}
EXPORT WINBOOL WINAPI FillConsoleOutputCharacterW(HANDLE h, WCHAR ch, DWORD n, COORD at, LPDWORD done) { if (!check(h, CON_OUT)) return FALSE; fill_cells(at, n, ch, attr); if (done) *done = n; return TRUE; }
EXPORT WINBOOL WINAPI FillConsoleOutputCharacterA(HANDLE h, CHAR ch, DWORD n, COORD at, LPDWORD done) { WCHAR w = 0; RtxToWide(cp_out, &ch, 1, &w, 1, NULL); return FillConsoleOutputCharacterW(h, w, n, at, done); }
/* a terminal has no way to change the colours of text that is there */
EXPORT WINBOOL WINAPI FillConsoleOutputAttribute(HANDLE h, WORD a, DWORD n, COORD at, LPDWORD done) { (void)a; (void)at; if (!check(h, CON_OUT)) return FALSE; if (done) *done = n; return TRUE; }

static void draw_at(COORD at, const WCHAR *s, SIZE_T n)
{
	char b[1024];
	int k = _snprintf(b, sizeof b, "\x1b" "7\x1b[%d;%dH", at.Y + 1, at.X + 1);
	raw_out(b, k);
	while (n) { SIZE_T m = n > 256 ? 256 : n; k = RtxFromWide(65001, s, m, b, sizeof b, NULL, FALSE, NULL); raw_out(b, k); s += m; n -= m; }
	raw_out("\x1b" "8", 2);
}
EXPORT WINBOOL WINAPI WriteConsoleOutputCharacterW(HANDLE h, LPCWSTR s, DWORD n, COORD at, LPDWORD done) { if (!check(h, CON_OUT)) return FALSE; EnterCriticalSection(&out_lock); draw_at(at, s, n); LeaveCriticalSection(&out_lock); if (done) *done = n; return TRUE; }
EXPORT WINBOOL WINAPI WriteConsoleOutputCharacterA(HANDLE h, LPCSTR s, DWORD n, COORD at, LPDWORD done)
{
	SIZE_T k = RtxToWide(cp_out, s, n, NULL, 0, NULL);
	WCHAR *w = mem_get(k * 2 + 2);
	RtxToWide(cp_out, s, n, w, k, NULL);
	BOOL r = WriteConsoleOutputCharacterW(h, w, k, at, done);
	mem_put(w);
	if (done) *done = n;
	return r;
}
EXPORT WINBOOL WINAPI WriteConsoleOutputAttribute(HANDLE h, const WORD *a, DWORD n, COORD at, LPDWORD done) { (void)a; (void)at; if (!check(h, CON_OUT)) return FALSE; if (done) *done = n; return TRUE; }

static BOOL draw_cells(HANDLE h, const CHAR_INFO *cells, COORD dim, COORD from, SMALL_RECT *to, BOOL wide)
{
	int c, r;
	if (!check(h, CON_OUT)) return FALSE;
	size(&c, &r);
	int x0 = to->Left, y0 = to->Top, x1 = to->Right < c - 1 ? to->Right : c - 1, y1 = to->Bottom < r - 1 ? to->Bottom : r - 1;
	if (x1 > x0 + dim.X - from.X - 1) x1 = x0 + dim.X - from.X - 1;
	if (y1 > y0 + dim.Y - from.Y - 1) y1 = y0 + dim.Y - from.Y - 1;
	SIZE_T max = (SIZE_T)(x1 - x0 + 1 > 0 ? x1 - x0 + 1 : 0) * 48 + 64;
	char *b = mem_get(max);
	EnterCriticalSection(&out_lock);
	raw_out("\x1b" "7", 2);
	for (int y = y0; y <= y1; y++) {
		SIZE_T k = _snprintf(b, max, "\x1b[%d;%dH", y + 1, x0 + 1);
		int have = -1;
		for (int x = x0; x <= x1; x++) {
			const CHAR_INFO *i = &cells[(y - y0 + from.Y) * dim.X + x - x0 + from.X];
			WCHAR w = i->Char.UnicodeChar;
			if (!wide) RtxToWide(cp_out, &i->Char.AsciiChar, 1, &w, 1, NULL);
			if (i->Attributes & COMMON_LVB_TRAILING_BYTE) continue;
			if ((i->Attributes & 0xff) != have) { k += sgr(i->Attributes, b + k, max - k); have = i->Attributes & 0xff; }
			if (w < 32) w = ' ';
			k += RtxFromWide(65001, &w, 1, b + k, max - k, NULL, FALSE, NULL);
		}
		raw_out(b, k);
	}
	SIZE_T k = sgr(attr, b, max);
	raw_out(b, k);
	raw_out("\x1b" "8", 2);
	LeaveCriticalSection(&out_lock);
	mem_put(b);
	to->Right = x1;
	to->Bottom = y1;
	return TRUE;
}
EXPORT WINBOOL WINAPI WriteConsoleOutputW(HANDLE h, const CHAR_INFO *c, COORD dim, COORD from, PSMALL_RECT to) { return draw_cells(h, c, dim, from, to, TRUE); }
EXPORT WINBOOL WINAPI WriteConsoleOutputA(HANDLE h, const CHAR_INFO *c, COORD dim, COORD from, PSMALL_RECT to) { return draw_cells(h, c, dim, from, to, FALSE); }

/* a terminal does not give its text back: blanks */
EXPORT WINBOOL WINAPI ReadConsoleOutputW(HANDLE h, PCHAR_INFO c, COORD dim, COORD at, PSMALL_RECT r) { (void)at; (void)r; if (!check(h, CON_OUT)) return FALSE; for (int i = 0; i < dim.X * dim.Y; i++) { c[i].Char.UnicodeChar = ' '; c[i].Attributes = 7; } return TRUE; }
EXPORT WINBOOL WINAPI ReadConsoleOutputA(HANDLE h, PCHAR_INFO c, COORD dim, COORD at, PSMALL_RECT r) { return ReadConsoleOutputW(h, c, dim, at, r); }
EXPORT WINBOOL WINAPI ReadConsoleOutputCharacterW(HANDLE h, LPWSTR s, DWORD n, COORD at, LPDWORD got) { (void)at; if (!check(h, CON_OUT)) return FALSE; for (DWORD i = 0; i < n; i++) s[i] = ' '; *got = n; return TRUE; }
EXPORT WINBOOL WINAPI ReadConsoleOutputCharacterA(HANDLE h, LPSTR s, DWORD n, COORD at, LPDWORD got) { (void)at; if (!check(h, CON_OUT)) return FALSE; memset(s, ' ', n); *got = n; return TRUE; }
EXPORT WINBOOL WINAPI ReadConsoleOutputAttribute(HANDLE h, LPWORD a, DWORD n, COORD at, LPDWORD got) { (void)at; if (!check(h, CON_OUT)) return FALSE; for (DWORD i = 0; i < n; i++) a[i] = 7; *got = n; return TRUE; }

/* whole lines can be moved with the scroll region; other shapes stay where they are */
EXPORT WINBOOL WINAPI ScrollConsoleScreenBufferW(HANDLE h, const SMALL_RECT *s, const SMALL_RECT *clip, COORD to, const CHAR_INFO *f)
{
	int c, r;
	(void)clip;
	if (!check(h, CON_OUT)) return FALSE;
	size(&c, &r);
	int top = s->Top < 0 ? 0 : s->Top, bottom = s->Bottom >= r ? r - 1 : s->Bottom, d = to.Y - s->Top;
	if (s->Left > 0 || s->Right < c - 1 || to.X != s->Left || !d) return TRUE;
	if (d <= -(bottom - top + 1) || d >= r) { fill_cells((COORD){ 0, top }, (bottom - top + 1) * c, ' ', f->Attributes); return TRUE; }
	EnterCriticalSection(&out_lock);
	raw_out("\x1b" "7", 2);
	if (d < 0) { out("\x1b[%d;%dr", (top + d < 0 ? 0 : top + d) + 1, bottom + 1); out("\x1b[%dS", -d, 0); }
	else { out("\x1b[%d;%dr", top + 1, (bottom + d >= r ? r - 1 : bottom + d) + 1); out("\x1b[%dT", d, 0); }
	raw_out("\x1b[r\x1b" "8", 5);
	LeaveCriticalSection(&out_lock);
	return TRUE;
}
EXPORT WINBOOL WINAPI ScrollConsoleScreenBufferA(HANDLE h, const SMALL_RECT *s, const SMALL_RECT *clip, COORD to, const CHAR_INFO *f) { return ScrollConsoleScreenBufferW(h, s, clip, to, f); }

/* ---- window, title, fonts ------------------------------------------------------------------------------------------------------ */

EXPORT HWND WINAPI GetConsoleWindow(void) { return NULL; }
/* until a program sets one it is what the program was started with */
static BOOL titled;
static BOOL have_title(void)
{
	if (!ntab) return fail(ERROR_INVALID_HANDLE);
	const UNICODE_STRING *t = &rx_peb()->ProcessParameters->WindowTitle;
	if (!titled) { titled = TRUE; if (t->Buffer) lstrcpynW(title, t->Buffer, COUNT(title)); }
	set_error(0);
	return TRUE;
}
EXPORT DWORD WINAPI GetConsoleTitleW(LPWSTR s, DWORD n) { if (!have_title()) return 0; DWORD k = wcslen(title); if (n) lstrcpynW(s, title, n); return k; }
EXPORT DWORD WINAPI GetConsoleTitleA(LPSTR s, DWORD n) { if (!have_title()) return 0; return to_ansi(title, wcslen(title), s, n); }
EXPORT WINBOOL WINAPI SetConsoleTitleW(LPCWSTR s)
{
	char b[2100];
	if (!ntab) return fail(ERROR_INVALID_HANDLE);
	titled = TRUE;
	lstrcpynW(title, s, COUNT(title));
	int k = _snprintf(b, sizeof b, "\x1b]0;");
	SIZE_T n = RtxFromWide(65001, title, wcslen(title) > 500 ? 500 : wcslen(title), b + k, sizeof b - k - 1, NULL, FALSE, NULL);
	for (SIZE_T i = 0; i < n; i++) if ((BYTE)b[k + i] < 32) b[k + i] = ' ';
	b[k + n] = 7;
	if (kind_of(GetStdHandle(STD_OUTPUT_HANDLE)) || kind_of(GetStdHandle(STD_ERROR_HANDLE))) raw_out(b, k + n + 1);
	return TRUE;
}
EXPORT WINBOOL WINAPI SetConsoleTitleA(LPCSTR s) { WTMP(w, s); return SetConsoleTitleW(w.s); }
EXPORT DWORD WINAPI GetConsoleOriginalTitleW(LPWSTR s, DWORD n) { return GetConsoleTitleW(s, n); }

EXPORT WINBOOL WINAPI AllocConsole(void)
{
	if (ntab) return fail(ERROR_ACCESS_DENIED);
	if (!tty_open()) return FALSE;
	HANDLE i = console_open(L"CONIN$", GENERIC_READ, NULL), o = console_open(L"CONOUT$", GENERIC_WRITE, NULL);
	if (i == INVALID_HANDLE_VALUE) return FALSE;
	if (!GetStdHandle(STD_INPUT_HANDLE)) SetStdHandle(STD_INPUT_HANDLE, i);
	if (!GetStdHandle(STD_OUTPUT_HANDLE)) SetStdHandle(STD_OUTPUT_HANDLE, o);
	if (!GetStdHandle(STD_ERROR_HANDLE)) SetStdHandle(STD_ERROR_HANDLE, o);
	return TRUE;
}
EXPORT WINBOOL WINAPI AttachConsole(DWORD pid) { (void)pid; return AllocConsole(); }
EXPORT WINBOOL WINAPI FreeConsole(void) { console_end(); for (LONG i = 0; i < ntab; i++) tab[i].h = NULL; ntab = 0; return TRUE; }
EXPORT DWORD WINAPI GetConsoleProcessList(LPDWORD p, DWORD n) { if (!ntab) { set_error(ERROR_INVALID_HANDLE); return 0; } if (n) p[0] = GetCurrentProcessId(); return 1; }
EXPORT WINBOOL WINAPI GetConsoleDisplayMode(LPDWORD m) { *m = 0; return TRUE; }
EXPORT WINBOOL WINAPI SetConsoleDisplayMode(HANDLE h, DWORD m, PCOORD c) { (void)h; (void)m; (void)c; return fail(ERROR_CALL_NOT_IMPLEMENTED); }
EXPORT COORD WINAPI GetLargestConsoleWindowSize(HANDLE h) { int c, r; if (!check(h, CON_OUT)) return (COORD){ 0, 0 }; size(&c, &r); return (COORD){ c, r }; }
EXPORT WINBOOL WINAPI SetConsoleWindowInfo(HANDLE h, WINBOOL abs, const SMALL_RECT *r) { (void)abs; (void)r; return check(h, CON_OUT); }
EXPORT WINBOOL WINAPI SetConsoleScreenBufferSize(HANDLE h, COORD c) { (void)c; return check(h, CON_OUT); }
EXPORT WINBOOL WINAPI GetNumberOfConsoleMouseButtons(LPDWORD n) { *n = 3; return TRUE; }
EXPORT WINBOOL WINAPI GetCurrentConsoleFont(HANDLE h, WINBOOL max, PCONSOLE_FONT_INFO f) { (void)max; if (!check(h, CON_OUT)) return FALSE; f->nFont = 0; f->dwFontSize = (COORD){ 8, 16 }; return TRUE; }
EXPORT WINBOOL WINAPI GetCurrentConsoleFontEx(HANDLE h, WINBOOL max, PCONSOLE_FONT_INFOEX f)
{
	(void)max;
	if (!check(h, CON_OUT)) return FALSE;
	if (f->cbSize != sizeof *f) return fail(ERROR_INVALID_PARAMETER);
	f->nFont = 0; f->dwFontSize = (COORD){ 8, 16 }; f->FontFamily = 54; f->FontWeight = 400;
	wcscpy(f->FaceName, L"Consolas");
	return TRUE;
}
EXPORT WINBOOL WINAPI SetCurrentConsoleFontEx(HANDLE h, WINBOOL max, PCONSOLE_FONT_INFOEX f) { (void)max; (void)f; return check(h, CON_OUT); }
EXPORT COORD WINAPI GetConsoleFontSize(HANDLE h, DWORD n) { (void)n; return check(h, CON_OUT) ? (COORD){ 8, 16 } : (COORD){ 0, 0 }; }
EXPORT WINBOOL WINAPI GetConsoleSelectionInfo(PCONSOLE_SELECTION_INFO i) { memset(i, 0, sizeof *i); return TRUE; }
EXPORT WINBOOL WINAPI GetConsoleHistoryInfo(PCONSOLE_HISTORY_INFO i) { i->HistoryBufferSize = 50; i->NumberOfHistoryBuffers = 4; i->dwFlags = 0; return TRUE; }
EXPORT WINBOOL WINAPI SetConsoleHistoryInfo(PCONSOLE_HISTORY_INFO i) { (void)i; return TRUE; }
EXPORT DWORD WINAPI GetConsoleAliasW(LPWSTR a, LPWSTR b, DWORD n, LPWSTR exe) { (void)a; (void)b; (void)n; (void)exe; set_error(ERROR_GEN_FAILURE); return 0; }
EXPORT WINBOOL WINAPI AddConsoleAliasW(LPWSTR a, LPWSTR b, LPWSTR exe) { (void)a; (void)b; (void)exe; return TRUE; }

/* a second screen buffer is the terminal's alternate screen */
EXPORT HANDLE WINAPI CreateConsoleScreenBuffer(DWORD access, DWORD share, const SECURITY_ATTRIBUTES *sa, DWORD flags, LPVOID data)
{
	(void)share; (void)flags; (void)data;
	HANDLE h = console_open(L"CONOUT$", access | GENERIC_WRITE, sa);
	for (LONG i = 0; h != INVALID_HANDLE_VALUE && i < ntab; i++) if (tab[i].h == h) tab[i].kind = CON_OUT | CON_ALT;
	return h;
}
EXPORT WINBOOL WINAPI SetConsoleActiveScreenBuffer(HANDLE h)
{
	BOOL want = kind_of(h) & CON_ALT;
	if (h && !check(h, CON_OUT)) return FALSE;
	if (!want != !alternate) { raw_out(want ? "\x1b[?1049h" : "\x1b[?1049l", 8); alternate = want; }
	return TRUE;
}

EXPORT HRESULT WINAPI CreatePseudoConsole(COORD c, HANDLE in, HANDLE o, DWORD f, HPCON *p) { (void)c; (void)in; (void)o; (void)f; (void)p; return E_NOTIMPL; }
EXPORT HRESULT WINAPI ResizePseudoConsole(HPCON p, COORD c) { (void)p; (void)c; return E_NOTIMPL; }
EXPORT VOID WINAPI ClosePseudoConsole(HPCON p) { (void)p; }

/* ---- Ctrl+C ---------------------------------------------------------------------------------------------------------------------- */

/*
 * The terminal sends SIGINT (Ctrl+C) and SIGQUIT (Ctrl+\, taken as Ctrl+Break),
 * a closed one SIGHUP, and SIGTERM asks for the same end. winstart only counts
 * them and wakes a thread, which calls the program's handlers. Without handlers
 * the signals keep their usual effect.
 */
#define NSIG 4
static const BYTE console_sig[NSIG] = { 2, 3, 1, 15 };
static volatile LONG signals[4];                /* C, break, close, all of them */
static PHANDLER_ROUTINE handlers[32];
static ULONG nhandlers;
static BOOL ignore_c, counting;

static DWORD WINAPI run_handlers(LPVOID arg)
{
	LONG seen[3] = { 0 };
	(void)arg;
	for (;;) {
		LONG k = signals[3];
		for (DWORD what = 0; what < 3; what++) while (seen[what] != signals[what]) {
			seen[what]++;
			BOOL done = !what && ignore_c;
			for (ULONG i = nhandlers; i-- > 0 && !done; ) done = handlers[i](what);
			/* a closed console ends the program whatever its handlers say */
			if (!done || what == 2) ExitProcess(STATUS_CONTROL_C_EXIT);
		}
		lx(202, (LONG_PTR)&signals[3], 128 /* wait, private */, k, 0, 0, 0);
	}
}

/* from the first handler on */
static BOOL count_signals(void)
{
	HANDLE h = CreateThread(NULL, 0x20000, run_handlers, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
	if (!h) return FALSE;
	NtClose(h);
	BOOL ok = TRUE;
	for (int i = 0; i < NSIG; i++) if (console_sig[i] != 2 || !ignore_c) ok &= NT_SUCCESS(NtRtxSignal(console_sig[i], RTX_SIG_COUNT, signals));
	return ok;
}

EXPORT WINBOOL WINAPI SetConsoleCtrlHandler(PHANDLER_ROUTINE fn, WINBOOL add)
{
	static RTL_SRWLOCK lock;
	BOOL ok = FALSE;
	RtlAcquireSRWLockExclusive(&lock);
	if (!fn) {
		ignore_c = add;
		ok = NT_SUCCESS(NtRtxSignal(2, add ? RTX_SIG_IGNORE : counting ? RTX_SIG_COUNT : RTX_SIG_DEFAULT, signals));
	} else if (add) {
		if (nhandlers < COUNT(handlers)) { handlers[nhandlers++] = fn; ok = TRUE; }
		if (ok && !counting && !(ok = counting = count_signals())) nhandlers--;
	} else for (ULONG i = nhandlers; i-- > 0 && !ok; )
		if (handlers[i] == fn) { nhandlers--; memmove(&handlers[i], &handlers[i + 1], (nhandlers - i) * sizeof *handlers); ok = TRUE; }
	RtlReleaseSRWLockExclusive(&lock);
	return ok ? TRUE : fail(ERROR_INVALID_PARAMETER);
}

/* window size changes interrupt the wait for keys */
#ifdef _WIN64
struct sigact { void *fn; ULONG64 flags; void *restorer; ULONG64 mask; };
extern void sig_restorer(void);                 /* fiber.S */

static __attribute__((sysv_abi)) void size_changed(int sig)
{
	static const ULONG64 one = 1;
	(void)sig;
	if (wake >= 0) lx(1, wake, (LONG_PTR)&one, 8, 0, 0, 0);
}
static void on_signal(void)
{
	static LONG once;
	struct sigact a = { size_changed, 0x1c000000 /* RESTART | ONSTACK | RESTORER */, sig_restorer, 0 };
	if (!InterlockedExchange(&once, 1)) lx(13, 28, (LONG_PTR)&a, 0, 8, 0, 0);
}
#else
static void on_signal(void) { }                 /* a handler is 64-bit code; the change is seen at the next key */
#endif

EXPORT WINBOOL WINAPI GenerateConsoleCtrlEvent(DWORD what, DWORD group)
{
	if (what > CTRL_BREAK_EVENT) return fail(ERROR_INVALID_PARAMETER);
	return lx(62 /* kill */, group ? -(LONG_PTR)group : 0, what == CTRL_C_EVENT ? 2 : 3, 0, 0, 0, 0) >= 0 ? TRUE : fail(ERROR_INVALID_PARAMETER);
}
