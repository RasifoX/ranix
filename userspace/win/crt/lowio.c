/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * lowio.c: files by number (_open, _read, _write ...), text mode with its
 * CR LF pairs and ctrl-Z, and the Unicode text modes.
 */
#include "crt.h"
#include <emmintrin.h>

struct fd *g_fds[FDS_MAX / FDS_BLOCK];
#ifdef MSVCRT
struct fd g_no_fd = { .h = INVALID_HANDLE_VALUE };       /* __badioinfo */
#endif
int g_umask;

#define NO_CONSOLE ((HANDLE)(LONG_PTR)-2)       /* stdin of a program without one */

static struct fd *fd_block(int b)
{
	struct fd *v = g_fds[b];
	if (v || !(v = calloc(FDS_BLOCK, sizeof *v))) return v;
	for (int i = 0; i < FDS_BLOCK; i++) { InitializeCriticalSection(&v[i].lock); v[i].h = INVALID_HANDLE_VALUE; }
	return g_fds[b] = v;
}

/* the lowest free number, taken (FD_OPEN) and locked */
static int fd_new(struct fd **out)
{
	lock(LOCK_FDS);
	for (int b = 0; b < FDS_MAX / FDS_BLOCK; b++) {
		struct fd *v = fd_block(b);
		if (!v) break;
		for (int i = 0; i < FDS_BLOCK; i++) {
			if (v[i].flags & FD_OPEN) continue;
			EnterCriticalSection(&v[i].lock);
			v[i].flags = FD_OPEN;
			v[i].mode = v[i].nahead = 0;
			v[i].raw = 0;
			v[i].h = INVALID_HANDLE_VALUE;
			unlock(LOCK_FDS);
			*out = &v[i];
			return b * FDS_BLOCK + i;
		}
	}
	unlock(LOCK_FDS);
	return fail(EMFILE);
}

struct fd *fd_get(int i)
{
	struct fd *f = fd_at(i);
	if (f) {
		EnterCriticalSection(&f->lock);
		if (f->flags & FD_OPEN) return f;
		LeaveCriticalSection(&f->lock);
	}
	ptd()->doserr = 0;
	errno = EBADF;
	return NULL;
}

/* the first three are the standard handles of a console program as well */
static void std_handle(int i, HANDLE h)
{
	static const DWORD id[3] = { STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE };
	if (i < 3 && g_app != 2) SetStdHandle(id[i], h);
}
static void fd_set(int i, struct fd *f, HANDLE h) { f->h = h; std_handle(i, h); }
static void fd_drop(struct fd *f) { f->flags = 0; f->h = INVALID_HANDLE_VALUE; fd_put(f); }

/* FD_DEV, FD_PIPE, 0, or -1 when the handle is no file */
static int kind_of(HANDLE h)
{
	SetLastError(0);
	switch (GetFileType(h) & ~FILE_TYPE_REMOTE) {
	case FILE_TYPE_DISK: return 0;
	case FILE_TYPE_CHAR: return FD_DEV;
	case FILE_TYPE_PIPE: return FD_PIPE;
	}
	DWORD e = GetLastError();
	if (!e) return 0;
	dos_error(e);
	return -1;
}

/* ---- read ----------------------------------------------------------------------------- */

static int raw_read(struct fd *f, void *buf, unsigned n)
{
	DWORD got;
	if (ReadFile(f->h, buf, n, &got, NULL)) return got;
	DWORD e = GetLastError();
	if (e == ERROR_BROKEN_PIPE || e == ERROR_HANDLE_EOF) return 0;
	dos_error(e);
	if (e == ERROR_ACCESS_DENIED) errno = EBADF;    /* opened for writing only */
	return -1;
}

/* bytes the file gave already, then the file; ahead bytes alone are an answer unless they are a lone CR */
static int fill(struct fd *f, char *b, unsigned n)
{
	unsigned have = 0;
	for (; have < n && have < f->nahead; have++) b[have] = f->ahead[have];
	f->nahead -= have;
	memmove(f->ahead, f->ahead + have, f->nahead);
	if (have == n || (have && !(have == 1 && *b == '\r'))) return have;
	int r = raw_read(f, b + have, n - have);
	return r < 0 && !have ? r : (int)have + (r > 0 ? r : 0);
}

/* bytes that were read but not used go back: into the file, or to the next read of a pipe */
static void unread(struct fd *f, const char *b, int n)
{
	LARGE_INTEGER back = { .QuadPart = -n };
	if (!n) return;
	f->raw -= n;
	if (!(f->flags & (FD_DEV | FD_PIPE)) && SetFilePointerEx(f->h, back, NULL, FILE_CURRENT)) return;
	memcpy(f->ahead, b, n);
	f->nahead = n;
	f->raw += n;
}

/* first CR or ctrl-Z of n bytes */
static int special(const char *b, int n)
{
	const __m128i cr = _mm_set1_epi8('\r'), z = _mm_set1_epi8(26);
	int i = 0;
	for (; i + 16 <= n; i += 16) {
		__m128i v = _mm_loadu_si128((const __m128i *)(b + i));
		int m = _mm_movemask_epi8(_mm_or_si128(_mm_cmpeq_epi8(v, cr), _mm_cmpeq_epi8(v, z)));
		if (m) return i + __builtin_ctz(m);
	}
	for (; i < n; i++) if (b[i] == '\r' || b[i] == 26) break;
	return i;
}

static int read_text(struct fd *f, char *b, int n)
{
	int got = fill(f, b, n);
	if (got <= 0) return got;
	f->raw = got;
	int s = special(b, got), d = s;
	while (s < got) {
		if (b[s] == 26) {
			if (f->flags & FD_DEV) b[d++] = 26;
			else f->flags |= FD_EOF;        /* nothing more until somebody seeks */
			break;
		}
		if (b[s] == '\r') {
			if (s + 1 < got) {
				if (b[s + 1] == '\n') { b[d++] = '\n'; s += 2; } else b[d++] = b[s++];
			} else {                        /* the pair may be cut: look one further */
				char next;
				int r = fill(f, &next, 1);
				s++;
				if (r == 1) f->raw++;
				if (r == 1 && next == '\n') { b[d++] = '\n'; break; }
				b[d++] = '\r';
				if (r == 1) unread(f, &next, 1);
				break;
			}
		}
		int k = special(b + s, got - s);
		memmove(b + d, b + s, k);
		d += k;
		s += k;
	}
	return d;
}

/* UTF-16 text: from a UTF-16 or UTF-8 file */
static int read_wide(struct fd *f, WCHAR *b, int n)
{
	int got, k = 0, d = 0;
	if (f->mode == TEXT_UTF16) {
		got = fill(f, (char *)b, n * 2);
		if (got <= 0) return got;
		f->raw = got;
		if (got & 1) {
			int r = fill(f, (char *)b + got, 1);
			if (r == 1) { got++; f->raw++; } else got--;
		}
		k = got / 2;
	} else {
		char *t = malloc(n);
		if (!t) return fail(ENOMEM);
		got = fill(f, t, n);
		if (got <= 0) { free(t); return got; }
		f->raw = got;
		/* a character that is cut at the end waits for the next read */
		int cut = 0;
		for (int i = 1; i <= 3 && i <= got; i++) {
			BYTE c = t[got - i];
			if ((c & 0xc0) == 0x80) continue;
			if (c >= 0xc0 && i < (c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : 2)) cut = i;
			break;
		}
		if (cut && cut < got) unread(f, t + got - cut, cut);
		else if (cut) {                 /* nothing but the beginning of one */
			while (got < 4) {
				int r = raw_read(f, t + got, 1);
				if (r != 1) break;
				got++; f->raw++;
				if (got == ((BYTE)*t >= 0xf0 ? 4 : (BYTE)*t >= 0xe0 ? 3 : 2)) break;
			}
			cut = 0;
		}
		k = MultiByteToWideChar(CP_UTF8, 0, t, got - cut, b, n);
		free(t);
	}
	for (int s = 0; s < k; s++) {
		if (b[s] == 26 && !(f->flags & FD_DEV)) { f->flags |= FD_EOF; break; }
		if (b[s] == '\r' && s + 1 < k && b[s + 1] == '\n') continue;
		if (b[s] == '\r' && s + 1 == k) {
			char next[2];
			int size = f->mode == TEXT_UTF16 ? 2 : 1, r = fill(f, next, size);
			if (r == size) f->raw += r;
			if (r == size && next[0] == '\n' && (size == 1 || !next[1])) { b[d++] = '\n'; break; }
			if (r > 0) unread(f, next, r);
		}
		b[d++] = b[s];
	}
	return d * 2;
}

static int console_wide(struct fd *f, WCHAR *b, int n)
{
	DWORD got, d = 0;
	if (!ReadConsoleW(f->h, b, n, &got, NULL)) { dos_error(GetLastError()); return -1; }
	for (DWORD s = 0; s < got; s++) if (b[s] != '\r' || s + 1 == got || b[s + 1] != '\n') b[d++] = b[s];
	return d * 2;
}

static int fd_read(struct fd *f, void *buf, unsigned n)
{
	DWORD m;
	if (n > INT_MAX) return fail(EINVAL);
	if (!n || (f->flags & FD_EOF)) return 0;
	if (!(f->flags & FD_TEXT)) return f->nahead ? fill(f, buf, n) : raw_read(f, buf, n);
	if (f->mode == TEXT_ANSI) return read_text(f, buf, n);
	if (n & 1) return fail(EINVAL);
	if ((f->flags & FD_DEV) && GetConsoleMode(f->h, &m)) return console_wide(f, buf, n / 2);
	return read_wide(f, buf, n / 2);
}

EXPORT int __cdecl _read(int i, void *buf, unsigned n)
{
	struct fd *f = fd_get(i);
	if (!f) return -1;
	int r = buf || !n ? fd_read(f, buf, n) : fail(EINVAL);
	fd_put(f);
	return r;
}

/* ---- write -------------------------------------------------------------------------------- */

static int raw_write(struct fd *f, const void *b, unsigned n)
{
	DWORD done;
	OVERLAPPED end = { .Offset = ~0u, .OffsetHigh = ~0u };          /* at the end, whoever moved it */
	if (WriteFile(f->h, b, n, &done, (f->flags & FD_APPEND) && !(f->flags & (FD_DEV | FD_PIPE)) ? &end : NULL)) {
		if (!done && n) { ptd()->doserr = 0; return fail(ENOSPC); }
		return done;
	}
	DWORD e = GetLastError();
	dos_error(e);
	if (e == ERROR_ACCESS_DENIED) errno = EBADF;
	if (e == ERROR_NO_DATA) errno = EPIPE;
	return -1;
}

static int write_text(struct fd *f, const char *s, int n)
{
	char t[8192];
	int done = 0;
	const char *nl = memchr(s, '\n', n);
	if (!nl) return raw_write(f, s, n);
	while (done < n) {
		int k = 0, from = done;
		while (done < n && k < (int)sizeof t - 1) {
			int run = nl ? nl - (s + done) : n - done, room = sizeof t - 1 - k;
			if (run) {
				if (run > room) run = room;
				memcpy(t + k, s + done, run);
				k += run;
				done += run;
				if (run == room) break;
				continue;
			}
			t[k++] = '\r';
			t[k++] = '\n';
			done++;
			nl = done < n ? memchr(s + done, '\n', n - done) : NULL;
		}
		int r = raw_write(f, t, k);
		if (r == k) continue;
		if (r <= 0) return from ? from : r;
		for (; r > 0; r--, from++) if (s[from] == '\n') r--;    /* what of it went out */
		return from;
	}
	return n;
}

static int write_wide(struct fd *f, const WCHAR *s, int n)
{
	DWORD m;
	BOOL con = (f->flags & FD_DEV) && GetConsoleMode(f->h, &m);
	WCHAR t[1024];
	char u[3 * COUNT(t)];
	for (int i = 0; i < n; ) {
		int k = 0;
		if (f->nahead == 2) { memcpy(t, f->ahead, 2); k = 1; f->nahead = 0; }   /* first half of a pair */
		for (; i < n && k < (int)COUNT(t) - 2; i++) {
			if (s[i] == '\n' && !con) t[k++] = '\r';
			t[k++] = s[i];
		}
		if (f->mode == TEXT_UTF8 && !con && (t[k - 1] & 0xfc00) == 0xd800) { memcpy(f->ahead, &t[--k], 2); f->nahead = 2; }
		if (con) {
			DWORD done;
			if (!WriteConsoleW(f->h, t, k, &done, NULL)) { dos_error(GetLastError()); return -1; }
		} else if (f->mode == TEXT_UTF16) {
			if (raw_write(f, t, k * 2) < 0) return -1;
		} else {
			int c = WideCharToMultiByte(CP_UTF8, 0, t, k, u, sizeof u, NULL, NULL);
			if (c && raw_write(f, u, c) < 0) return -1;
		}
	}
	return n * 2;
}

static int fd_write(struct fd *f, const void *b, unsigned n)
{
	if (n > INT_MAX) return fail(EINVAL);
	if (!n) return 0;
	if (!(f->flags & FD_TEXT)) return raw_write(f, b, n);
	if (f->mode == TEXT_ANSI) return write_text(f, b, n);
	return n & 1 ? fail(EINVAL) : write_wide(f, b, n / 2);
}

EXPORT int __cdecl _write(int i, const void *buf, unsigned n)
{
	struct fd *f = fd_get(i);
	if (!f) return -1;
	int r = buf || !n ? fd_write(f, buf, n) : fail(EINVAL);
	fd_put(f);
	return r;
}

/* ---- position and size ----------------------------------------------------------------------- */

static LONG64 fd_seek(struct fd *f, LONG64 off, int how)
{
	LARGE_INTEGER d = { .QuadPart = off }, at;
	if (f->flags & (FD_DEV | FD_PIPE)) return fail(ESPIPE);
	if (how == FILE_CURRENT) d.QuadPart -= f->nahead;
	if (!SetFilePointerEx(f->h, d, &at, how)) { dos_error(GetLastError()); return -1; }
	f->flags &= ~FD_EOF;
	f->nahead = 0;
	return at.QuadPart;
}
EXPORT LONG64 __cdecl _lseeki64(int i, LONG64 off, int how)
{
	struct fd *f = fd_get(i);
	if (!f) return -1;
	LONG64 r = how >= 0 && how <= 2 ? fd_seek(f, off, how) : fail(EINVAL);
	fd_put(f);
	return r;
}
EXPORT LONG __cdecl _lseek(int i, LONG off, int how)
{
	LONG64 r = _lseeki64(i, off, how);
	return r > LONG_MAX ? fail(EINVAL) : (LONG)r;
}
EXPORT LONG64 __cdecl _telli64(int i) { return _lseeki64(i, 0, 1); }
EXPORT LONG __cdecl _tell(int i) { return _lseek(i, 0, 1); }

EXPORT LONG64 __cdecl _filelengthi64(int i)
{
	LARGE_INTEGER n;
	struct fd *f = fd_get(i);
	if (!f) return -1;
	LONG64 r = -1;
	if (GetFileSizeEx(f->h, &n)) r = n.QuadPart; else dos_error(GetLastError());
	fd_put(f);
	return r;
}
EXPORT LONG __cdecl _filelength(int i) { LONG64 n = _filelengthi64(i); return n > LONG_MAX ? fail(EOVERFLOW) : (LONG)n; }
EXPORT int __cdecl _eof(int i)
{
	LONG64 at = _telli64(i), n = at < 0 ? -1 : _filelengthi64(i);
	return at < 0 || n < 0 ? -1 : at >= n;
}

EXPORT int __cdecl _chsize_s(int i, LONG64 size)
{
	struct fd *f;
	NEED(size >= 0, EINVAL);
	if (!(f = fd_get(i))) return EBADF;
	LARGE_INTEGER zero = { .QuadPart = 0 }, old, n = { .QuadPart = size };
	int e = 0;
	/* a longer file reads as zeros there */
	if (!SetFilePointerEx(f->h, zero, &old, FILE_CURRENT) || !SetFilePointerEx(f->h, n, NULL, FILE_BEGIN) || !SetEndOfFile(f->h)) {
		DWORD d = GetLastError();
		dos_error(d);
		if (d == ERROR_ACCESS_DENIED) errno = EACCES;
		e = errno;
	}
	SetFilePointerEx(f->h, old, NULL, FILE_BEGIN);
	fd_put(f);
	return e;
}
EXPORT int __cdecl _chsize(int i, LONG size) { return _chsize_s(i, size) ? -1 : 0; }
EXPORT int __cdecl _commit(int i)
{
	struct fd *f = fd_get(i);
	if (!f) return -1;
	int r = 0;
	if (!FlushFileBuffers(f->h)) { ptd()->doserr = GetLastError(); r = fail(EBADF); }
	fd_put(f);
	return r;
}

/* mode: 0 unlock, 1 and 3 ten tries, 2 and 4 one */
EXPORT int __cdecl _locking(int i, int mode, LONG n)
{
	struct fd *f;
	NEED(n >= 0 && mode >= 0 && mode <= 4, -1);
	if (!(f = fd_get(i))) return -1;
	LARGE_INTEGER zero = { .QuadPart = 0 }, at;
	BOOL ok = SetFilePointerEx(f->h, zero, &at, FILE_CURRENT);
	for (int k = 0; ok; k++) {
		if (mode == 0) ok = UnlockFile(f->h, at.LowPart, at.HighPart, n, 0);
		else ok = LockFile(f->h, at.LowPart, at.HighPart, n, 0);
		if (ok || mode == 0 || mode == 2 || mode == 4 || k == 9) break;
		Sleep(1000);
		ok = TRUE;
	}
	if (!ok) { dos_error(GetLastError()); if (mode == 1 || mode == 3) errno = EDEADLOCK; }
	fd_put(f);
	return ok ? 0 : -1;
}

/* ---- open and close ------------------------------------------------------------------------------ */

/* which Unicode a text file is in: by its first bytes, or `mode` for an empty one that gets them */
static BOOL marks(struct fd *f, int flags, BOOL can_read, BOOL can_write)
{
	static const BYTE bom8[3] = { 0xef, 0xbb, 0xbf }, bom16[2] = { 0xff, 0xfe };
	LARGE_INTEGER size, at = { .QuadPart = 0 };
	BYTE b[3] = { 0 };
	f->mode = flags & O_U8TEXT_ ? TEXT_UTF8 : TEXT_UTF16;
	if (f->flags & (FD_DEV | FD_PIPE)) return TRUE;
	if (!GetFileSizeEx(f->h, &size)) return TRUE;
	if (!size.QuadPart) {
		if (!can_write) return TRUE;
		return f->mode == TEXT_UTF8 ? raw_write(f, bom8, 3) == 3 : raw_write(f, bom16, 2) == 2;
	}
	int n = can_read ? raw_read(f, b, 3) : 0;
	if (n < 0) return FALSE;
	if (n == 3 && !memcmp(b, bom8, 3)) { f->mode = TEXT_UTF8; at.QuadPart = 3; }
	else if (n >= 2 && !memcmp(b, bom16, 2)) { f->mode = TEXT_UTF16; at.QuadPart = 2; }
	else if (n >= 2 && b[0] == 0xfe && b[1] == 0xff) { errno = EINVAL; return FALSE; }      /* the other byte order */
	else if (flags & O_WTEXT_) f->mode = TEXT_ANSI;
	SetFilePointerEx(f->h, at, NULL, FILE_BEGIN);
	return TRUE;
}

int fd_open(const WCHAR *name, int flags, int share, int mode)
{
	SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, !(flags & O_NOINHERIT_) };
	DWORD access, how, attr = FILE_ATTRIBUTE_NORMAL, sh;
	struct fd *f;
	if (!(flags & (O_TEXT_ | O_BINARY_ | O_WTEXT_ | O_U16TEXT_ | O_U8TEXT_))) flags |= g_fmode;
	BOOL uni = (flags & (O_WTEXT_ | O_U16TEXT_ | O_U8TEXT_)) != 0;
	switch (flags & 3) {
	case O_RDONLY_: access = GENERIC_READ; break;
	case O_WRONLY_: access = GENERIC_WRITE | (uni ? GENERIC_READ : 0); break;       /* the mark must be read */
	case O_RDWR_: access = GENERIC_READ | GENERIC_WRITE; break;
	default: NEED(0, -1);
	}
	switch (share) {
	case 0x10: sh = 0; break;
	case 0x20: sh = FILE_SHARE_READ; break;
	case 0x30: sh = FILE_SHARE_WRITE; break;
	case 0x40: sh = FILE_SHARE_READ | FILE_SHARE_WRITE; break;
	case 0x80: sh = access == GENERIC_READ ? FILE_SHARE_READ : 0; break;
	default: NEED(0, -1);
	}
	switch (flags & (O_CREAT_ | O_EXCL_ | O_TRUNC_)) {
	case 0: case O_EXCL_: how = OPEN_EXISTING; break;
	case O_CREAT_: how = OPEN_ALWAYS; break;
	case O_CREAT_ | O_EXCL_: case O_CREAT_ | O_EXCL_ | O_TRUNC_: how = CREATE_NEW; break;
	case O_CREAT_ | O_TRUNC_: how = CREATE_ALWAYS; break;
	default: how = TRUNCATE_EXISTING;
	}
	if ((flags & O_CREAT_) && !(mode & ~g_umask & 0x80)) attr = FILE_ATTRIBUTE_READONLY;
	if (flags & O_TEMPORARY_) { attr |= FILE_FLAG_DELETE_ON_CLOSE; access |= DELETE; sh |= FILE_SHARE_DELETE; }
	if (flags & O_SHORT_LIVED_) attr |= FILE_ATTRIBUTE_TEMPORARY;
	if (flags & O_OBTAIN_DIR_) attr |= FILE_FLAG_BACKUP_SEMANTICS;
	if (flags & O_SEQUENTIAL_) attr |= FILE_FLAG_SEQUENTIAL_SCAN;
	else if (flags & O_RANDOM_) attr |= FILE_FLAG_RANDOM_ACCESS;

	int i = fd_new(&f);
	if (i < 0) return -1;
	HANDLE h = CreateFileW(name, access, sh, &sa, how, attr, NULL);
	if (h == INVALID_HANDLE_VALUE && uni && (flags & 3) == O_WRONLY_) h = CreateFileW(name, access &= ~GENERIC_READ, sh, &sa, how, attr, NULL);
	int kind = h == INVALID_HANDLE_VALUE ? -1 : kind_of(h);
	if (kind < 0) {
		if (h == INVALID_HANDLE_VALUE) dos_error(GetLastError()); else CloseHandle(h);
		fd_drop(f);
		return -1;
	}
	f->flags = FD_OPEN | kind | (flags & O_NOINHERIT_ ? FD_NOINHERIT : 0) | (flags & O_APPEND_ ? FD_APPEND : 0) | (flags & O_BINARY_ ? 0 : FD_TEXT);
	fd_set(i, f, h);
	if (uni && !marks(f, flags, access & GENERIC_READ, access & GENERIC_WRITE)) { CloseHandle(h); fd_drop(f); return -1; }
	/* a ctrl-Z at the end of a text file would hide what is written behind it */
	if ((f->flags & FD_TEXT) && !uni && !kind && (flags & 3) == O_RDWR_ && !(flags & (O_TRUNC_ | O_EXCL_))) {
		LARGE_INTEGER last = { .QuadPart = -1 }, zero = { .QuadPart = 0 };
		char c = 0;
		if (SetFilePointerEx(h, last, &last, FILE_END)) {
			if (raw_read(f, &c, 1) == 1 && c == 26 && SetFilePointerEx(h, last, NULL, FILE_BEGIN)) SetEndOfFile(h);
			SetFilePointerEx(h, zero, NULL, FILE_BEGIN);
		}
	}
	fd_put(f);
	return i;
}

EXPORT int __cdecl _wopen(const WCHAR *name, int flags, ...)
{
	va_list a;
	va_start(a, flags);
	int mode = flags & O_CREAT_ ? va_arg(a, int) : 0;
	va_end(a);
	NEED(name, -1);
	return fd_open(name, flags, 0x40, mode);
}
EXPORT int __cdecl _open(const char *name, int flags, ...)
{
	va_list a;
	va_start(a, flags);
	int mode = flags & O_CREAT_ ? va_arg(a, int) : 0;
	va_end(a);
	NEED(name, -1);
	WTMP(w, name);
	return fd_open(w.s, flags, 0x40, mode);
}
EXPORT int __cdecl _wsopen(const WCHAR *name, int flags, int share, ...)
{
	va_list a;
	va_start(a, share);
	int mode = flags & O_CREAT_ ? va_arg(a, int) : 0;
	va_end(a);
	NEED(name, -1);
	return fd_open(name, flags, share, mode);
}
EXPORT int __cdecl _sopen(const char *name, int flags, int share, ...)
{
	va_list a;
	va_start(a, share);
	int mode = flags & O_CREAT_ ? va_arg(a, int) : 0;
	va_end(a);
	NEED(name, -1);
	WTMP(w, name);
	return fd_open(w.s, flags, share, mode);
}
EXPORT int __cdecl _wsopen_s(int *out, const WCHAR *name, int flags, int share, int mode)
{
	NEED(out, EINVAL);
	*out = -1;
	NEED(name && !(mode & ~0x180), EINVAL);
	*out = fd_open(name, flags, share, mode);
	return *out < 0 ? errno : 0;
}
EXPORT int __cdecl _sopen_s(int *out, const char *name, int flags, int share, int mode) { WTMP(w, name); return _wsopen_s(out, w.s, flags, share, mode); }
/* what _open and the like of the UCRT headers call */
EXPORT int __cdecl _wsopen_dispatch(const WCHAR *name, int flags, int share, int mode, int *out, int secure)
{
	(void)secure;
	NEED(out, EINVAL);
	*out = -1;
	NEED(name, EINVAL);
	*out = fd_open(name, flags, share, mode);
	return *out < 0 ? errno : 0;
}
EXPORT int __cdecl _sopen_dispatch(const char *name, int flags, int share, int mode, int *out, int secure) { WTMP(w, name); return _wsopen_dispatch(w.s, flags, share, mode, out, secure); }
EXPORT int __cdecl _wcreat(const WCHAR *name, int mode) { NEED(name, -1); return fd_open(name, O_CREAT_ | O_TRUNC_ | O_RDWR_, 0x40, mode); }
EXPORT int __cdecl _creat(const char *name, int mode) { NEED(name, -1); WTMP(w, name); return fd_open(w.s, O_CREAT_ | O_TRUNC_ | O_RDWR_, 0x40, mode); }

EXPORT int __cdecl _close(int i)
{
	struct fd *f = fd_get(i);
	if (!f) return -1;
	HANDLE h = f->h;
	int r = 0;
	/* stdout and stderr are often one handle: the last of them closes it */
	BOOL shared = (i == 1 || i == 2) && g_fds[0][3 - i].flags & FD_OPEN && g_fds[0][3 - i].h == h;
	std_handle(i, NULL);
	fd_drop(f);
	if (h != NO_CONSOLE && h != INVALID_HANDLE_VALUE && !shared && !CloseHandle(h)) { dos_error(GetLastError()); r = -1; }
	return r;
}

EXPORT intptr_t __cdecl _get_osfhandle(int i)
{
	struct fd *f = fd_get(i);
	if (!f) return -1;
	intptr_t h = (intptr_t)f->h;
	fd_put(f);
	return h;
}

EXPORT int __cdecl _open_osfhandle(intptr_t h, int flags)
{
	struct fd *f;
	int kind = kind_of((HANDLE)h);
	if (kind < 0) return -1;
	int i = fd_new(&f);
	if (i < 0) return -1;
	f->flags = FD_OPEN | kind | (flags & O_APPEND_ ? FD_APPEND : 0) | (flags & O_NOINHERIT_ ? FD_NOINHERIT : 0)
		| (flags & (O_TEXT_ | O_WTEXT_ | O_U16TEXT_ | O_U8TEXT_) ? FD_TEXT : 0);
	f->mode = flags & O_U8TEXT_ ? TEXT_UTF8 : flags & (O_WTEXT_ | O_U16TEXT_) ? TEXT_UTF16 : TEXT_ANSI;
	fd_set(i, f, (HANDLE)h);
	fd_put(f);
	return i;
}

static BOOL copy_handle(HANDLE h, HANDLE *out)
{
	if (h == NO_CONSOLE) { *out = h; return TRUE; }
	if (DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), out, 0, TRUE, DUPLICATE_SAME_ACCESS)) return TRUE;
	dos_error(GetLastError());
	return FALSE;
}

EXPORT int __cdecl _dup(int i)
{
	struct fd *f = fd_get(i), *g;
	HANDLE h;
	if (!f) return -1;
	struct fd was = *f;
	int j = copy_handle(f->h, &h) ? fd_new(&g) : -1;
	fd_put(f);
	if (j < 0) return -1;
	g->flags = was.flags & ~FD_NOINHERIT;
	g->mode = was.mode;
	fd_set(j, g, h);
	fd_put(g);
	return j;
}

EXPORT int __cdecl _dup2(int i, int j)
{
	struct fd *f = fd_get(i), *g;
	HANDLE h;
	if (!f) return -1;
	struct fd was = *f;
	fd_put(f);
	if ((unsigned)j >= FDS_MAX) return fail(EBADF);
	if (i == j) return 0;
	if (!copy_handle(was.h, &h)) return -1;
	lock(LOCK_FDS);
	g = fd_block(j / FDS_BLOCK) ? fd_at(j) : NULL;
	unlock(LOCK_FDS);
	if (!g) { CloseHandle(h); return fail(ENOMEM); }
	if (g->flags & FD_OPEN) _close(j);
	EnterCriticalSection(&g->lock);
	g->flags = was.flags & ~FD_NOINHERIT;
	g->mode = was.mode;
	g->nahead = 0;
	fd_set(j, g, h);
	fd_put(g);
	return 0;
}

EXPORT int __cdecl _pipe(int *fds, unsigned size, int flags)
{
	SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, !(flags & O_NOINHERIT_) };
	HANDLE h[2];
	NEED(fds, -1);
	fds[0] = fds[1] = -1;
	if (!(flags & (O_TEXT_ | O_BINARY_ | O_WTEXT_ | O_U16TEXT_ | O_U8TEXT_))) flags |= g_fmode;
	if (!CreatePipe(&h[0], &h[1], &sa, size)) { dos_error(GetLastError()); return -1; }
	for (int k = 0; k < 2; k++) {
		if ((fds[k] = _open_osfhandle((intptr_t)h[k], flags & ~O_APPEND_)) >= 0) continue;
		CloseHandle(h[k]);
		if (k) _close(fds[0]); else CloseHandle(h[1]);
		fds[0] = fds[1] = -1;
		return -1;
	}
	return 0;
}

EXPORT int __cdecl _isatty(int i)
{
	struct fd *f = fd_at(i);
	if (f && (f->flags & FD_OPEN)) return f->flags & FD_DEV;
	errno = EBADF;
	return 0;
}

EXPORT int __cdecl _setmode(int i, int mode)
{
	NEED(mode == O_TEXT_ || mode == O_BINARY_ || mode == O_WTEXT_ || mode == O_U8TEXT_ || mode == O_U16TEXT_, -1);
	struct fd *f = fd_get(i);
	if (!f) return -1;
	int old = !(f->flags & FD_TEXT) ? O_BINARY_ : f->mode == TEXT_ANSI ? O_TEXT_ : f->mode == TEXT_UTF8 ? O_U8TEXT_ : O_U16TEXT_;
	if (mode == O_BINARY_) f->flags &= ~FD_TEXT; else f->flags |= FD_TEXT;
	f->mode = mode == O_U8TEXT_ ? TEXT_UTF8 : mode == O_WTEXT_ || mode == O_U16TEXT_ ? TEXT_UTF16 : TEXT_ANSI;
	fd_put(f);
	return old;
}

EXPORT int __cdecl _umask(int m) { int o = g_umask; g_umask = m & 0x180; return o; }
EXPORT int __cdecl _umask_s(int m, int *old) { NEED(old && !(m & ~0x180), EINVAL); *old = _umask(m); return 0; }

/* ---- what a child inherits: count, flags of each, handle of each ------------------------------------- */

int fd_dup_child(BYTE **block, USHORT *size)
{
	int n = 0;
	for (int i = 0; i < FDS_MAX; i++) { struct fd *f = fd_at(i); if (f && (f->flags & (FD_OPEN | FD_NOINHERIT)) == FD_OPEN) n = i + 1; }
	if (n > (65535 - 4) / 9) n = (65535 - 4) / 9;
	*size = 4 + n * 9;
	BYTE *b = *block = calloc(1, *size);
	if (!b) return ENOMEM;
	*(int *)b = n;
	for (int i = 0; i < n; i++) {
		struct fd *f = fd_at(i);
		BOOL give = f && (f->flags & (FD_OPEN | FD_NOINHERIT)) == FD_OPEN;
		b[4 + i] = give ? f->flags : 0;
		*(UNALIGNED HANDLE *)(b + 4 + n + i * 8) = give ? f->h : INVALID_HANDLE_VALUE;
	}
	return 0;
}

void lowio_init(void)
{
	STARTUPINFOW si;
	static const DWORD id[3] = { STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE };
	fd_block(0);
	GetStartupInfoW(&si);
	if (si.lpReserved2 && si.cbReserved2 >= 4) {
		int n = *(UNALIGNED int *)si.lpReserved2;
		if (n > (si.cbReserved2 - 4) / 9) n = (si.cbReserved2 - 4) / 9;
		for (int i = 0; i < n && i < FDS_MAX; i++) {
			BYTE flags = si.lpReserved2[4 + i];
			HANDLE h = *(UNALIGNED HANDLE *)(si.lpReserved2 + 4 + n + i * 8);
			if (!(flags & FD_OPEN) || h == INVALID_HANDLE_VALUE || h == NO_CONSOLE) continue;
			if (!(flags & FD_PIPE) && GetFileType(h) == FILE_TYPE_UNKNOWN) continue;
			if (!fd_block(i / FDS_BLOCK)) break;
			fd_at(i)->flags = flags;
			fd_at(i)->h = h;
		}
	}
	for (int i = 0; i < 3; i++) {
		struct fd *f = fd_at(i);
		if (f->flags & FD_OPEN) { f->flags |= FD_TEXT; continue; }
		HANDLE h = GetStdHandle(id[i]);
		int kind = h && h != INVALID_HANDLE_VALUE ? kind_of(h) : -1;
		f->flags = FD_OPEN | FD_TEXT | (kind < 0 ? FD_DEV : kind);
		f->h = kind < 0 ? NO_CONSOLE : h;
	}
}
