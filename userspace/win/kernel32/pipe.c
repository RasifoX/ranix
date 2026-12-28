/* SPDX-License-Identifier: EUPL-1.2 */
/* pipe.c: anonymous and named pipes, serial ports */
#include "k32.h"

#define FSCTL_PIPE_DISCONNECT_  0x110004
#define FSCTL_PIPE_LISTEN_      0x110008
#define FSCTL_PIPE_PEEK_        0x11400c
#define FSCTL_PIPE_TRANSCEIVE_  0x11c017
#define FSCTL_PIPE_WAIT_        0x110018

/* "\\.\pipe\x" to "\??\pipe\x", which the kernel keeps apart from files */
static BOOL pipe_name(const WCHAR *s, WCHAR *out)
{
	if (_wcsnicmp(s, L"\\\\.\\pipe\\", 9)) return fail(ERROR_INVALID_NAME);
	SIZE_T n = wcslen(s + 9);
	if (!n || n > 256) return fail(ERROR_INVALID_NAME);
	wcscpy(out, L"\\??\\pipe\\");
	wcscpy(out + 9, s + 9);
	return TRUE;
}

EXPORT HANDLE WINAPI CreateNamedPipeW(LPCWSTR name, DWORD open, DWORD mode, DWORD max, DWORD out, DWORD in, DWORD timeout, LPSECURITY_ATTRIBUTES sa)
{
	WCHAR b[280];
	UNICODE_STRING u;
	OBJECT_ATTRIBUTES oa;
	IO_STATUS_BLOCK io;
	HANDLE h;
	if (!pipe_name(name, b)) return INVALID_HANDLE_VALUE;
	RtlInitUnicodeString(&u, b);
	InitializeObjectAttributes(&oa, &u, OBJ_CASE_INSENSITIVE | (sa && sa->bInheritHandle ? OBJ_INHERIT : 0), NULL, sa ? sa->lpSecurityDescriptor : NULL);
	ULONG access = SYNCHRONIZE, share = 0, opt = 0;
	if (open & PIPE_ACCESS_INBOUND) { access |= GENERIC_READ; share |= FILE_SHARE_WRITE; }
	if (open & PIPE_ACCESS_OUTBOUND) { access |= GENERIC_WRITE; share |= FILE_SHARE_READ; }
	if (!share) { set_error(ERROR_INVALID_PARAMETER); return INVALID_HANDLE_VALUE; }
	if (open & FILE_FLAG_WRITE_THROUGH) opt |= FILE_WRITE_THROUGH;
	if (!(open & FILE_FLAG_OVERLAPPED)) opt |= FILE_SYNCHRONOUS_IO_NONALERT;
	LARGE_INTEGER t = { .QuadPart = (LONG64)(timeout ? timeout : 50) * -10000 };
	NTSTATUS st = NtCreateNamedPipeFile(&h, access, &oa, &io, share, open & FILE_FLAG_FIRST_PIPE_INSTANCE ? FILE_CREATE : FILE_OPEN_IF, opt,
		mode & PIPE_TYPE_MESSAGE ? 1 : 0, mode & PIPE_READMODE_MESSAGE ? 1 : 0, mode & PIPE_NOWAIT ? 1 : 0, max >= PIPE_UNLIMITED_INSTANCES ? ~0u : max, in, out, &t);
	if (!good(st)) return INVALID_HANDLE_VALUE;
	set_error(io.Information == FILE_CREATED_ ? 0 : ERROR_ALREADY_EXISTS);
	return h;
}
EXPORT HANDLE WINAPI CreateNamedPipeA(LPCSTR name, DWORD open, DWORD mode, DWORD max, DWORD out, DWORD in, DWORD t, LPSECURITY_ATTRIBUTES sa) { WTMP(w, name); return CreateNamedPipeW(w.s, open, mode, max, out, in, t, sa); }

EXPORT WINBOOL WINAPI CreatePipe(PHANDLE rd, PHANDLE wr, LPSECURITY_ATTRIBUTES sa, DWORD size)
{
	static LONG serial;
	char a[80];
	WCHAR b[80];
	UNICODE_STRING u;
	OBJECT_ATTRIBUTES oa;
	IO_STATUS_BLOCK io;
	LARGE_INTEGER t = { .QuadPart = -1200000000ll };
	int n = _snprintf(a, sizeof a, "\\??\\pipe\\Win32Pipes.%08x.%08x", (unsigned)GetCurrentProcessId(), (unsigned)InterlockedIncrement(&serial));
	for (int i = 0; i <= n; i++) b[i] = a[i];
	RtlInitUnicodeString(&u, b);
	InitializeObjectAttributes(&oa, &u, OBJ_CASE_INSENSITIVE | (sa && sa->bInheritHandle ? OBJ_INHERIT : 0), NULL, NULL);
	if (!size) size = 4096;
	if (!good(NtCreateNamedPipeFile(rd, GENERIC_READ | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE, &oa, &io, FILE_SHARE_WRITE, FILE_CREATE, FILE_SYNCHRONOUS_IO_NONALERT, 0, 0, 0, 1, size, size, &t))) return FALSE;
	NTSTATUS st = NtOpenFile(wr, GENERIC_WRITE | FILE_READ_ATTRIBUTES | SYNCHRONIZE, &oa, &io, FILE_SHARE_READ, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE);
	if (NT_SUCCESS(st)) return TRUE;
	NtClose(*rd);
	return good(st);
}

EXPORT WINBOOL WINAPI ConnectNamedPipe(HANDLE h, LPOVERLAPPED ov)
{
	IO_STATUS_BLOCK io, *p = ov ? (void *)ov : &io;
	if (ov) ov->Internal = STATUS_PENDING;
	NTSTATUS st = NtFsControlFile(h, ov ? (HANDLE)((ULONG_PTR)ov->hEvent & ~1ull) : NULL, NULL, !ov || (ULONG_PTR)ov->hEvent & 1 ? NULL : ov, p, FSCTL_PIPE_LISTEN_, NULL, 0, NULL, 0);
	if (st == STATUS_PENDING && !ov) { NtWaitForSingleObject(h, FALSE, NULL); st = io.Status; }
	if (st == STATUS_PENDING) return fail(ERROR_IO_PENDING);
	return good(st);
}
EXPORT WINBOOL WINAPI DisconnectNamedPipe(HANDLE h) { IO_STATUS_BLOCK io; return good(NtFsControlFile(h, NULL, NULL, NULL, &io, FSCTL_PIPE_DISCONNECT_, NULL, 0, NULL, 0)); }

typedef struct { ULONG state, available, messages, length; } PEEK;
EXPORT WINBOOL WINAPI PeekNamedPipe(HANDLE h, LPVOID buf, DWORD n, LPDWORD got, LPDWORD avail, LPDWORD left)
{
	IO_STATUS_BLOCK io;
	PEEK *p = mem_get(sizeof *p + n);
	NTSTATUS st = NtFsControlFile(h, NULL, NULL, NULL, &io, FSCTL_PIPE_PEEK_, NULL, 0, p, sizeof *p + n);
	DWORD k = 0;
	if (st == STATUS_BUFFER_OVERFLOW) st = STATUS_SUCCESS;
	if (NT_SUCCESS(st)) {
		k = io.Information > sizeof *p ? io.Information - sizeof *p : 0;
		if (buf) memcpy(buf, p + 1, k);
		if (got) *got = k;
		if (avail) *avail = p->available;
		if (left) *left = p->length > k ? p->length - k : 0;
	}
	mem_put(p);
	return good(st);
}

EXPORT WINBOOL WINAPI SetNamedPipeHandleState(HANDLE h, LPDWORD mode, LPDWORD collect, LPDWORD timeout)
{
	IO_STATUS_BLOCK io;
	(void)collect; (void)timeout;
	if (!mode) return TRUE;
	FILE_PIPE_INFORMATION i = { !!(*mode & PIPE_READMODE_MESSAGE), !!(*mode & PIPE_NOWAIT) };
	return good(NtSetInformationFile(h, &io, &i, sizeof i, FilePipeInformation));
}
EXPORT WINBOOL WINAPI GetNamedPipeInfo(HANDLE h, LPDWORD flags, LPDWORD out, LPDWORD in, LPDWORD max)
{
	IO_STATUS_BLOCK io;
	FILE_PIPE_LOCAL_INFORMATION l;
	if (!good(NtQueryInformationFile(h, &io, &l, sizeof l, FilePipeLocalInformation))) return FALSE;
	if (flags) *flags = (l.NamedPipeEnd ? PIPE_SERVER_END : PIPE_CLIENT_END) | (l.NamedPipeType ? PIPE_TYPE_MESSAGE : 0);
	if (out) *out = l.OutboundQuota;
	if (in) *in = l.InboundQuota;
	if (max) *max = l.MaximumInstances > 255 ? PIPE_UNLIMITED_INSTANCES : l.MaximumInstances;
	return TRUE;
}
EXPORT WINBOOL WINAPI GetNamedPipeHandleStateW(HANDLE h, LPDWORD state, LPDWORD inst, LPDWORD collect, LPDWORD timeout, LPWSTR user, DWORD max)
{
	IO_STATUS_BLOCK io;
	FILE_PIPE_INFORMATION i;
	FILE_PIPE_LOCAL_INFORMATION l;
	if (state) { if (!good(NtQueryInformationFile(h, &io, &i, sizeof i, FilePipeInformation))) return FALSE; *state = (i.ReadMode ? PIPE_READMODE_MESSAGE : 0) | (i.CompletionMode ? PIPE_NOWAIT : 0); }
	if (inst) { if (!good(NtQueryInformationFile(h, &io, &l, sizeof l, FilePipeLocalInformation))) return FALSE; *inst = l.CurrentInstances; }
	if (collect) *collect = 0;
	if (timeout) *timeout = 0;
	if (user && max) user[0] = 0;
	return TRUE;
}
EXPORT WINBOOL WINAPI GetNamedPipeHandleStateA(HANDLE h, LPDWORD state, LPDWORD inst, LPDWORD collect, LPDWORD timeout, LPSTR user, DWORD max) { if (user && max) user[0] = 0; return GetNamedPipeHandleStateW(h, state, inst, collect, timeout, NULL, 0); }
/* one user, one machine: a pipe partner is found by nothing here */
EXPORT WINBOOL WINAPI GetNamedPipeClientProcessId(HANDLE h, PULONG pid) { (void)h; (void)pid; return fail(ERROR_NOT_SUPPORTED); }
EXPORT WINBOOL WINAPI GetNamedPipeServerProcessId(HANDLE h, PULONG pid) { (void)h; (void)pid; return fail(ERROR_NOT_SUPPORTED); }
EXPORT WINBOOL WINAPI GetNamedPipeClientSessionId(HANDLE h, PULONG id) { (void)h; *id = 1; return TRUE; }
EXPORT WINBOOL WINAPI GetNamedPipeServerSessionId(HANDLE h, PULONG id) { (void)h; *id = 1; return TRUE; }
EXPORT WINBOOL WINAPI GetNamedPipeClientComputerNameW(HANDLE h, LPWSTR out, ULONG n) { (void)h; (void)out; (void)n; return fail(ERROR_PIPE_LOCAL); }

EXPORT WINBOOL WINAPI WaitNamedPipeW(LPCWSTR name, DWORD ms)
{
	WCHAR b[280];
	UNICODE_STRING u;
	OBJECT_ATTRIBUTES oa;
	IO_STATUS_BLOCK io;
	HANDLE h;
	if (!pipe_name(name, b)) return FALSE;
	RtlInitUnicodeString(&u, L"\\??\\pipe\\");
	InitializeObjectAttributes(&oa, &u, OBJ_CASE_INSENSITIVE, NULL, NULL);
	if (!good(NtOpenFile(&h, FILE_READ_ATTRIBUTES | SYNCHRONIZE, &oa, &io, FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_SYNCHRONOUS_IO_NONALERT))) return FALSE;
	/* FILE_PIPE_WAIT_FOR_BUFFER: timeout, name length, is there a timeout, name */
	struct { LARGE_INTEGER t; ULONG n; BOOLEAN given; WCHAR name[260]; } w;
	SIZE_T n = wcslen(b + 9);
	w.t.QuadPart = ms == NMPWAIT_WAIT_FOREVER ? (LONG64)0x8000000000000000ull : (LONG64)ms * -10000;
	w.given = ms != NMPWAIT_USE_DEFAULT_WAIT;
	w.n = n * 2;
	memcpy(w.name, b + 9, n * 2);
	NTSTATUS st = NtFsControlFile(h, NULL, NULL, NULL, &io, FSCTL_PIPE_WAIT_, &w, 14 + n * 2, NULL, 0);
	NtClose(h);
	return st == STATUS_IO_TIMEOUT ? fail(ERROR_SEM_TIMEOUT) : good(st);
}
EXPORT WINBOOL WINAPI WaitNamedPipeA(LPCSTR name, DWORD ms) { WTMP(w, name); return WaitNamedPipeW(w.s, ms); }

EXPORT WINBOOL WINAPI TransactNamedPipe(HANDLE h, LPVOID in, DWORD ni, LPVOID out, DWORD no, LPDWORD got, LPOVERLAPPED ov)
{
	IO_STATUS_BLOCK io, *p = ov ? (void *)ov : &io;
	NTSTATUS st = NtFsControlFile(h, ov ? ov->hEvent : NULL, NULL, ov, p, FSCTL_PIPE_TRANSCEIVE_, in, ni, out, no);
	if (st == STATUS_PENDING && !ov) { NtWaitForSingleObject(h, FALSE, NULL); st = io.Status; }
	if (st == STATUS_PENDING) return fail(ERROR_IO_PENDING);
	if (got) *got = p->Information;
	return st == STATUS_BUFFER_OVERFLOW ? fail(ERROR_MORE_DATA) : good(st);
}
EXPORT WINBOOL WINAPI CallNamedPipeW(LPCWSTR name, LPVOID in, DWORD ni, LPVOID out, DWORD no, LPDWORD got, DWORD ms)
{
	HANDLE h = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
	DWORD mode = PIPE_READMODE_MESSAGE;
	if (h == INVALID_HANDLE_VALUE) {
		if (last_error() != ERROR_PIPE_BUSY || !WaitNamedPipeW(name, ms)) return FALSE;
		h = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
		if (h == INVALID_HANDLE_VALUE) return FALSE;
	}
	SetNamedPipeHandleState(h, &mode, NULL, NULL);
	BOOL r = TransactNamedPipe(h, in, ni, out, no, got, NULL);
	DWORD e = last_error();
	NtClose(h);
	set_error(e);
	return r;
}

/* ---- serial ports: COMn is a tty ------------------------------------------------------------------- */

struct lxtermios { ULONG c_iflag, c_oflag, c_cflag, c_lflag; BYTE c_line, c_cc[19]; ULONG ispeed, ospeed; };
#define TCGETS2_ 0x802c542a
#define TCSETS2_ 0x402c542b
#define BOTHER_  0010000
enum { TIOCMGET_ = 0x5415, TIOCMBIS_ = 0x5416, TIOCMBIC_ = 0x5417, TCFLSH_ = 0x540b, FIONREAD_ = 0x541b, TIOCOUTQ_ = 0x5411, TIOCSBRK_ = 0x5427, TIOCCBRK_ = 0x5428 };

static LONG_PTR tty_ioctl(HANDLE h, ULONG code, void *arg)
{
	int fd;
	NTSTATUS st = NtRtxHandleToFd(h, 0, &fd);
	if (!NT_SUCCESS(st)) return -9;
	LONG_PTR r = lx(16, fd, code, (LONG_PTR)arg, 0, 0, 0);
	lx(3, fd, 0, 0, 0, 0, 0);
	return r;
}
static BOOL tty(HANDLE h, ULONG code, void *arg) { return tty_ioctl(h, code, arg) >= 0 ? TRUE : fail(ERROR_INVALID_HANDLE); }

EXPORT WINBOOL WINAPI GetCommState(HANDLE h, LPDCB d)
{
	struct lxtermios t;
	if (!tty(h, TCGETS2_, &t)) return FALSE;
	DWORD n = d->DCBlength;
	memset(d, 0, sizeof *d);
	d->DCBlength = n ? n : sizeof *d;
	d->BaudRate = t.ospeed;
	d->fBinary = 1;
	d->ByteSize = 5 + ((t.c_cflag & 060) >> 4);
	d->StopBits = t.c_cflag & 0100 ? TWOSTOPBITS : ONESTOPBIT;
	d->Parity = !(t.c_cflag & 0400) ? NOPARITY : t.c_cflag & 010000000000 ? (t.c_cflag & 01000 ? MARKPARITY : SPACEPARITY) : t.c_cflag & 01000 ? ODDPARITY : EVENPARITY;
	d->fParity = !!(t.c_iflag & 020);
	d->fOutX = !!(t.c_iflag & 02000);
	d->fInX = !!(t.c_iflag & 010000);
	d->fOutxCtsFlow = !!(t.c_cflag & 020000000000);
	d->fRtsControl = d->fOutxCtsFlow ? RTS_CONTROL_HANDSHAKE : RTS_CONTROL_ENABLE;
	d->fDtrControl = DTR_CONTROL_ENABLE;
	d->XonChar = 17; d->XoffChar = 19;
	return TRUE;
}
EXPORT WINBOOL WINAPI SetCommState(HANDLE h, LPDCB d)
{
	struct lxtermios t;
	if (!tty(h, TCGETS2_, &t)) return FALSE;
	if (d->ByteSize < 5 || d->ByteSize > 8) return fail(ERROR_INVALID_PARAMETER);
	t.c_iflag = (d->fOutX ? 02000 : 0) | (d->fInX ? 010000 : 0) | (d->fParity ? 020 : 0);
	t.c_oflag = 0;
	t.c_lflag = 0;
	t.c_cflag = BOTHER_ | 0200 | 04000 | (d->ByteSize - 5) << 4 | (d->StopBits == TWOSTOPBITS ? 0100 : 0) |
		(d->Parity == NOPARITY ? 0 : 0400) | (d->Parity == ODDPARITY || d->Parity == MARKPARITY ? 01000 : 0) |
		(d->Parity == MARKPARITY || d->Parity == SPACEPARITY ? 010000000000 : 0) | (d->fOutxCtsFlow ? 020000000000 : 0);
	t.ispeed = t.ospeed = d->BaudRate;
	t.c_cc[6] = 1;                          /* VMIN: a read gives what is there */
	t.c_cc[5] = 0;
	return tty(h, TCSETS2_, &t);
}
EXPORT WINBOOL WINAPI SetCommTimeouts(HANDLE h, LPCOMMTIMEOUTS c)
{
	struct lxtermios t;
	if (!tty(h, TCGETS2_, &t)) return FALSE;
	BOOL now = c->ReadIntervalTimeout == MAXDWORD && !c->ReadTotalTimeoutConstant;
	t.c_cc[6] = now || c->ReadTotalTimeoutConstant ? 0 : 1;
	t.c_cc[5] = c->ReadTotalTimeoutConstant ? (c->ReadTotalTimeoutConstant + 99) / 100 > 255 ? 255 : (c->ReadTotalTimeoutConstant + 99) / 100 : 0;
	return tty(h, TCSETS2_, &t);
}
EXPORT WINBOOL WINAPI GetCommTimeouts(HANDLE h, LPCOMMTIMEOUTS c)
{
	struct lxtermios t;
	if (!tty(h, TCGETS2_, &t)) return FALSE;
	memset(c, 0, sizeof *c);
	c->ReadTotalTimeoutConstant = t.c_cc[5] * 100;
	if (!t.c_cc[6] && !t.c_cc[5]) c->ReadIntervalTimeout = MAXDWORD;
	return TRUE;
}
EXPORT WINBOOL WINAPI SetupComm(HANDLE h, DWORD in, DWORD out) { struct lxtermios t; (void)in; (void)out; return tty(h, TCGETS2_, &t); }
EXPORT WINBOOL WINAPI PurgeComm(HANDLE h, DWORD what)
{
	int q = what & PURGE_RXCLEAR ? what & PURGE_TXCLEAR ? 2 : 0 : 1;
	if (what & (PURGE_RXABORT | PURGE_TXABORT)) CancelIoEx(h, NULL);
	return what & (PURGE_RXCLEAR | PURGE_TXCLEAR) ? tty(h, TCFLSH_, (void *)(LONG_PTR)q) : TRUE;
}
EXPORT WINBOOL WINAPI ClearCommError(HANDLE h, LPDWORD err, LPCOMSTAT s)
{
	int in = 0, out = 0;
	if (!tty(h, FIONREAD_, &in)) return FALSE;
	tty_ioctl(h, TIOCOUTQ_, &out);
	if (err) *err = 0;
	if (s) { memset(s, 0, sizeof *s); s->cbInQue = in; s->cbOutQue = out; }
	return TRUE;
}
EXPORT WINBOOL WINAPI EscapeCommFunction(HANDLE h, DWORD f)
{
	int bit;
	switch (f) {
	case SETDTR: bit = 2; return tty(h, TIOCMBIS_, &bit);
	case CLRDTR: bit = 2; return tty(h, TIOCMBIC_, &bit);
	case SETRTS: bit = 4; return tty(h, TIOCMBIS_, &bit);
	case CLRRTS: bit = 4; return tty(h, TIOCMBIC_, &bit);
	case SETBREAK: return tty(h, TIOCSBRK_, NULL);
	case CLRBREAK: return tty(h, TIOCCBRK_, NULL);
	}
	return fail(ERROR_INVALID_PARAMETER);
}
EXPORT WINBOOL WINAPI SetCommBreak(HANDLE h) { return EscapeCommFunction(h, SETBREAK); }
EXPORT WINBOOL WINAPI ClearCommBreak(HANDLE h) { return EscapeCommFunction(h, CLRBREAK); }
EXPORT WINBOOL WINAPI GetCommModemStatus(HANDLE h, LPDWORD s)
{
	int m;
	if (!tty(h, TIOCMGET_, &m)) return FALSE;
	*s = (m & 040 ? MS_CTS_ON : 0) | (m & 0400 ? MS_DSR_ON : 0) | (m & 0200 ? MS_RING_ON : 0) | (m & 0100 ? MS_RLSD_ON : 0);
	return TRUE;
}
EXPORT WINBOOL WINAPI SetCommMask(HANDLE h, DWORD m) { struct lxtermios t; (void)m; return tty(h, TCGETS2_, &t); }
EXPORT WINBOOL WINAPI GetCommMask(HANDLE h, LPDWORD m) { struct lxtermios t; *m = 0; return tty(h, TCGETS2_, &t); }
EXPORT WINBOOL WINAPI WaitCommEvent(HANDLE h, LPDWORD m, LPOVERLAPPED ov) { (void)h; (void)m; (void)ov; return fail(ERROR_NOT_SUPPORTED); }
EXPORT WINBOOL WINAPI GetCommProperties(HANDLE h, LPCOMMPROP p) { (void)h; (void)p; return fail(ERROR_NOT_SUPPORTED); }
EXPORT WINBOOL WINAPI GetCommConfig(HANDLE h, LPCOMMCONFIG c, LPDWORD n) { if (*n < sizeof *c) { *n = sizeof *c; return fail(ERROR_INSUFFICIENT_BUFFER); } memset(c, 0, sizeof *c); c->dwSize = sizeof *c; c->wVersion = 1; return GetCommState(h, &c->dcb); }

/* "COM1: baud=9600 parity=N data=8 stop=1" or "9600,n,8,1" */
EXPORT WINBOOL WINAPI BuildCommDCBW(LPCWSTR s, LPDCB d)
{
	const WCHAR *c = wcschr(s, ':');
	if (c && !_wcsnicmp(s, L"com", 3)) s = c + 1;
	d->ByteSize = 8; d->StopBits = ONESTOPBIT; d->Parity = NOPARITY; d->fBinary = 1;
	for (int field = 0; *s; field++) {
		while (*s == ' ' || *s == ',') s++;
		if (!*s) break;
		int what = field;
		if (!_wcsnicmp(s, L"baud=", 5)) { what = 0; s += 5; }
		else if (!_wcsnicmp(s, L"parity=", 7)) { what = 1; s += 7; }
		else if (!_wcsnicmp(s, L"data=", 5)) { what = 2; s += 5; }
		else if (!_wcsnicmp(s, L"stop=", 5)) { what = 3; s += 5; }
		else if (wcschr(s, '=') && field == 0) return fail(ERROR_INVALID_PARAMETER);
		DWORD v = 0;
		WCHAR first = *s | 32;
		while (*s >= '0' && *s <= '9') v = v * 10 + *s++ - '0';
		BOOL half = *s == '.';
		while (*s && *s != ' ' && *s != ',') s++;
		if (what == 0) d->BaudRate = v;
		else if (what == 1) d->Parity = first == 'o' ? ODDPARITY : first == 'e' ? EVENPARITY : first == 'm' ? MARKPARITY : first == 's' ? SPACEPARITY : NOPARITY;
		else if (what == 2) d->ByteSize = v;
		else if (what == 3) d->StopBits = v == 2 ? TWOSTOPBITS : half ? ONE5STOPBITS : ONESTOPBIT;
	}
	return TRUE;
}
EXPORT WINBOOL WINAPI BuildCommDCBA(LPCSTR s, LPDCB d) { WTMP(w, s); return BuildCommDCBW(w.s, d); }
