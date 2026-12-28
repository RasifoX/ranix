/* SPDX-License-Identifier: EUPL-1.2 */
/* stdio.c: streams */
#include "crt.h"

#define IOBS 20                 /* msvcrt exports so many of them as _iob */
#define BUFFER 4096             /* what a stream holds back at most, as on Windows */
#define READ_BUFFER 16384       /* reading ahead is not visible */
FILE_ g_iob[IOBS];

/* the others have their lock behind them; mingw's _lock_file relies on it */
struct xfile { FILE_ f; RTL_CRITICAL_SECTION lock; };
static struct xfile **g_more;
static int g_nmore, g_max = 512;

static BOOL is_iob(FILE_ *f) { return f >= g_iob && f < g_iob + IOBS; }
FILE_ *std_stream(int i) { return &g_iob[i]; }
void stream_lock(FILE_ *f) { EnterCriticalSection(is_iob(f) ? &g_lock[LOCK_STREAM0 + (f - g_iob)] : &((struct xfile *)f)->lock); }
void stream_unlock(FILE_ *f) { LeaveCriticalSection(is_iob(f) ? &g_lock[LOCK_STREAM0 + (f - g_iob)] : &((struct xfile *)f)->lock); }
static BOOL try_lock(FILE_ *f) { return TryEnterCriticalSection(is_iob(f) ? &g_lock[LOCK_STREAM0 + (f - g_iob)] : &((struct xfile *)f)->lock); }

EXPORT void __cdecl _lock_file(FILE_ *f) { if (f) stream_lock(f); }
EXPORT void __cdecl _unlock_file(FILE_ *f) { if (f) stream_unlock(f); }
EXPORT FILE_ *__cdecl __acrt_iob_func(unsigned i) { return &g_iob[i]; }
EXPORT FILE_ *__cdecl __iob_func(void) { return g_iob; }

/* a free stream, locked */
FILE_ *stream_new(int fd, int flag)
{
	FILE_ *f = NULL;
	lock(LOCK_STREAMS);
	for (int i = 3; i < IOBS && !f; i++) if (!(g_iob[i].flag & S_USED)) f = &g_iob[i];
	for (int i = 0; i < g_nmore && !f; i++) if (!(g_more[i]->f.flag & S_USED)) f = &g_more[i]->f;
	if (!f && g_nmore < FDS_MAX) {
		struct xfile *x = calloc(1, sizeof *x);
		struct xfile **v = !(g_nmore & 63) ? realloc(g_more, (g_nmore + 64) * sizeof *v) : g_more;
		if (x && v) {
			InitializeCriticalSection(&x->lock);
			g_more = v;
			g_more[g_nmore++] = x;
			f = &x->f;
		} else free(x);
	}
	if (f) {
		stream_lock(f);
		memset(f, 0, sizeof *f);
		f->file = fd;
		f->flag = flag | S_USED;
	} else errno = EMFILE;
	unlock(LOCK_STREAMS);
	return f;
}

/* ---- the buffer ---------------------------------------------------------------------- */

static void get_buffer(FILE_ *f)
{
	struct fd *d = fd_at(f->file);
	int n = d && !(d->flags & (FD_DEV | FD_PIPE)) && !(f->flag & (S_WRITE | S_RW)) ? READ_BUFFER : BUFFER;
	if ((f->base = malloc(n))) { f->flag |= S_MYBUF; f->bufsiz = n; }
	else { f->flag |= S_NOBUF; f->base = (char *)&f->charbuf; f->bufsiz = 2; }
	f->ptr = f->base;
	f->cnt = 0;
}
#define HAS_BUFFER (S_MYBUF | S_USERBUF | S_NOBUF)

/* what is in the buffer goes to the file; a stream for both directions may then turn */
int stream_flush(FILE_ *f)
{
	int r = 0;
	if (f->flag & S_STR) return 0;
	if ((f->flag & (S_READ | S_WRITE)) == S_WRITE && (f->flag & (S_MYBUF | S_USERBUF))) {
		int n = f->ptr - f->base;
		if (n > 0 && _write(f->file, f->base, n) != n) { f->flag |= S_ERR; r = EOF_; }
		else if (n > 0 && (f->flag & S_RW)) f->flag &= ~S_WRITE;
	} else if (UCRT_ && (f->flag & S_READ)) return 0;       /* input stays */
	f->ptr = f->base;
	f->cnt = 0;
	return r;
}

static LONG64 tell(FILE_ *);

static BOOL start_write(FILE_ *f)
{
	if (!(f->flag & (S_WRITE | S_RW)) || (f->flag & S_STR)) {
		errno = f->flag & S_STR ? ERANGE : EBADF;
		f->flag |= S_ERR;
		return FALSE;
	}
	if (f->flag & S_READ) {                 /* from reading to writing, at the place that was read to */
		if (f->cnt > 0) { LONG64 at = tell(f); if (at >= 0) _lseeki64(f->file, at, 0); }
		f->flag &= ~S_READ;
		f->ptr = f->base;
		f->cnt = 0;
	}
	f->flag = (f->flag | S_WRITE) & ~S_EOF;
	if (!(f->flag & HAS_BUFFER) && !((f == &g_iob[1] || f == &g_iob[2]) && _isatty(f->file))) get_buffer(f);
	return TRUE;
}

static BOOL start_read(FILE_ *f)
{
	if (f->flag & S_STR) return FALSE;
	if (!(f->flag & (S_READ | S_RW))) { errno = EBADF; f->flag |= S_ERR; return FALSE; }
	if (f->flag & S_WRITE) {
		if (stream_flush(f)) return FALSE;
		f->flag &= ~S_WRITE;
	}
	f->flag |= S_READ;
	if (!(f->flag & HAS_BUFFER)) get_buffer(f);
	return TRUE;
}

/* the buffer is empty: fill it, the first byte is the answer. Macros of old programs call these two by their names */
EXPORT int __cdecl _filbuf(FILE_ *f)
{
	if (!start_read(f)) return EOF_;
	int n = _read(f->file, f->base, f->flag & S_NOBUF ? 1 : f->bufsiz);
	f->ptr = f->base;
	f->cnt = 0;
	if (n <= 0) { f->flag |= n ? S_ERR : S_EOF; return EOF_; }
	f->cnt = n - 1;
	return (BYTE)*f->ptr++;
}

/* the buffer is full: empty it and take c */
EXPORT int __cdecl _flsbuf(int c, FILE_ *f)
{
	char b = c;
	if (!start_write(f)) return EOF_;
	if (!(f->flag & (S_MYBUF | S_USERBUF))) {
		f->cnt = 0;
		if (_write(f->file, &b, 1) == 1) return (BYTE)b;
		f->flag |= S_ERR;
		return EOF_;
	}
	int n = f->ptr - f->base, r = n > 0 ? _write(f->file, f->base, n) : 0;
	f->ptr = f->base + 1;
	f->cnt = f->bufsiz - 1;
	*f->base = b;
	if (r == n) return (BYTE)b;
	f->flag |= S_ERR;
	return EOF_;
}

int get_byte(FILE_ *f)
{
	if (__builtin_expect(f->cnt > 0 && (f->flag & (S_READ | S_STR)), 1)) { f->cnt--; return (BYTE)*f->ptr++; }
	return _filbuf(f);
}
int put_byte(int c, FILE_ *f)
{
	if (__builtin_expect(f->cnt > 0 && (f->flag & S_WRITE), 1)) { f->cnt--; return (BYTE)(*f->ptr++ = c); }
	return _flsbuf(c, f);
}

int unget_byte(int c, FILE_ *f)
{
	if (c == EOF_ || !(f->flag & (S_READ | S_RW)) || ((f->flag & S_RW) && (f->flag & S_WRITE))) return EOF_;
	if (!(f->flag & HAS_BUFFER)) get_buffer(f);
	if (f->ptr == f->base) {
		if (f->cnt >= f->bufsiz) return EOF_;
		memmove(f->base + 1, f->base, f->cnt);
		f->ptr++;
	}
	*--f->ptr = c;
	f->cnt++;
	f->flag = (f->flag & ~S_EOF) | S_READ;
	return (BYTE)c;
}

SIZE_T get_bytes(void *to, SIZE_T n, FILE_ *f)
{
	char *d = to;
	SIZE_T left = n;
	while (left) {
		if (f->cnt > 0 && (f->flag & S_READ)) {
			SIZE_T k = left < (SIZE_T)f->cnt ? left : (SIZE_T)f->cnt;
			memcpy(d, f->ptr, k);
			f->ptr += k;
			f->cnt -= k;
			d += k;
			left -= k;
			continue;
		}
		if (!start_read(f)) break;
		if (left < (SIZE_T)f->bufsiz) {
			int c = _filbuf(f);
			if (c == EOF_) break;
			*d++ = c;
			left--;
			continue;
		}
		/* whole buffers go to their place at once */
		SIZE_T k = left - left % f->bufsiz;
		int r = _read(f->file, d, k > 0x7ffff000 ? 0x7ffff000 : (unsigned)k);
		f->ptr = f->base;
		if (r <= 0) { f->flag |= r ? S_ERR : S_EOF; break; }
		d += r;
		left -= r;
	}
	return n - left;
}

SIZE_T put_bytes(const void *from, SIZE_T n, FILE_ *f)
{
	const char *s = from;
	SIZE_T left = n;
	while (left) {
		if (f->cnt > 0 && (f->flag & S_WRITE)) {
			SIZE_T k = left < (SIZE_T)f->cnt ? left : (SIZE_T)f->cnt;
			memcpy(f->ptr, s, k);
			f->ptr += k;
			f->cnt -= k;
			s += k;
			left -= k;
			continue;
		}
		if (!start_write(f)) break;
		BOOL buffered = (f->flag & (S_MYBUF | S_USERBUF)) != 0;
		if (buffered && left < (SIZE_T)f->bufsiz) {
			if (_flsbuf(*s, f) == EOF_) break;
			s++;
			left--;
			continue;
		}
		if (buffered && f->ptr > f->base) {
			int k = f->ptr - f->base;
			f->ptr = f->base;
			f->cnt = 0;
			if (_write(f->file, f->base, k) != k) { f->flag |= S_ERR; break; }
		}
		SIZE_T k = buffered ? left - left % f->bufsiz : left;
		int r = _write(f->file, s, k > 0x7ffff000 ? 0x7ffff000 : (unsigned)k);
		if (r <= 0) { f->flag |= S_ERR; break; }
		s += r;
		left -= r;
	}
	return n - left;
}

/* ---- wide characters: as they are in binary and Unicode text files, multibyte in the others ------------ */

static BOOL raw_wide(FILE_ *f)
{
	struct fd *d = fd_at(f->file);
	return d && (!(d->flags & FD_TEXT) || d->mode != TEXT_ANSI);
}

WCHAR get_wide(FILE_ *f)
{
	char b[5];
	WCHAR w;
	if (raw_wide(f)) {
		if (f->cnt >= 2 && (f->flag & S_READ)) { memcpy(&w, f->ptr, 2); f->ptr += 2; f->cnt -= 2; return w; }
		int lo = get_byte(f), hi = lo == EOF_ ? EOF_ : get_byte(f);
		return hi == EOF_ ? WEOF_ : (WCHAR)(lo | hi << 8);
	}
	for (int n = 0; n < 4; ) {
		int c = get_byte(f);
		if (c == EOF_) { if (n) errno = EILSEQ; return WEOF_; }
		b[n++] = c;
		int r = mb_to_wide(lc_now(), &w, b, n);
		if (r >= 0) return w;
		if (r == -1) break;
	}
	errno = EILSEQ;
	f->flag |= S_ERR;
	return WEOF_;
}

WCHAR put_wide(WCHAR w, FILE_ *f) { return put_wides(&w, 1, f) ? w : WEOF_; }

BOOL put_wides(const WCHAR *s, SIZE_T n, FILE_ *f)
{
	char b[1024];
	if (raw_wide(f)) return put_bytes(s, n * 2, f) == n * 2;
	struct lcdata *l = lc_now();
	int k = 0;
	for (SIZE_T i = 0; i < n; i++) {
		int r;
		if (l->cp == CP_UTF8 && l->mb_max > 1 && (s[i] & 0xfc00) == 0xd800 && i + 1 < n && (s[i + 1] & 0xfc00) == 0xdc00) {
			r = WideCharToMultiByte(CP_UTF8, 0, s + i, 2, b + k, 4, NULL, NULL);
			i++;
		} else r = wide_to_mb(l, b + k, s[i]);
		if (r < 0) { if (k) put_bytes(b, k, f); errno = EILSEQ; f->flag |= S_ERR; return FALSE; }
		k += r;
		if (k > (int)sizeof b - 8) { if (put_bytes(b, k, f) != (SIZE_T)k) return FALSE; k = 0; }
	}
	return !k || put_bytes(b, k, f) == (SIZE_T)k;
}

WCHAR unget_wide(WCHAR w, FILE_ *f)
{
	char b[5];
	if (w == WEOF_) return w;
	int n = 2;
	if (raw_wide(f)) memcpy(b, &w, 2);
	else if ((n = wide_to_mb(lc_now(), b, w)) < 0) { errno = EILSEQ; return WEOF_; }
	while (n) if (unget_byte((BYTE)b[--n], f) == EOF_) return WEOF_;
	return w;
}

/* ---- open and close ------------------------------------------------------------------------------------------ */

static BOOL parse_mode(const WCHAR *m, int *oflag, int *sflag)
{
	BOOL plus = FALSE, kind = FALSE;
	while (*m == ' ') m++;
	switch (*m++) {
	case 'r': *oflag = O_RDONLY_; *sflag = S_READ; break;
	case 'w': *oflag = O_WRONLY_ | O_CREAT_ | O_TRUNC_; *sflag = S_WRITE; break;
	case 'a': *oflag = O_WRONLY_ | O_CREAT_ | O_APPEND_; *sflag = S_WRITE; break;
	default: return FALSE;
	}
	if (g_commode & S_COMMIT) *sflag |= S_COMMIT;
	for (; *m && *m != ','; m++) switch (*m) {
	case ' ': break;
	case '+': if (plus) return FALSE; plus = TRUE; *oflag = (*oflag & ~3) | O_RDWR_; *sflag = (*sflag & ~(S_READ | S_WRITE)) | S_RW; break;
	case 'b': if (kind) return FALSE; kind = TRUE; *oflag |= O_BINARY_; break;
	case 't': if (kind) return FALSE; kind = TRUE; *oflag |= O_TEXT_; break;
	case 'c': *sflag |= S_COMMIT; break;
	case 'n': *sflag &= ~S_COMMIT; break;
	case 'S': *oflag |= O_SEQUENTIAL_; break;
	case 'R': *oflag |= O_RANDOM_; break;
	case 'T': *oflag |= O_SHORT_LIVED_; break;
	case 'D': *oflag |= O_TEMPORARY_; break;
	case 'N': *oflag |= O_NOINHERIT_; break;
	case 'x': if (!(*oflag & O_TRUNC_)) return FALSE; *oflag |= O_EXCL_; break;
	default: return FALSE;
	}
	if (!*m) return TRUE;
	for (m++; *m == ' '; m++) ;
	if (wcsncmp(m, L"ccs", 3)) return FALSE;
	for (m += 3; *m == ' '; m++) ;
	if (*m++ != '=') return FALSE;
	while (*m == ' ') m++;
	if (!_wcsnicmp(m, L"UTF-8", 5)) *oflag |= O_U8TEXT_;
	else if (!_wcsnicmp(m, L"UTF-16LE", 8)) *oflag |= O_U16TEXT_;
	else if (!_wcsnicmp(m, L"UNICODE", 7)) *oflag |= O_WTEXT_;
	else return FALSE;
	return TRUE;
}

/* into `f` for freopen, otherwise into a new one */
static FILE_ *open_stream(const WCHAR *name, const WCHAR *mode, int share, FILE_ *f)
{
	int o, s;
	if (!parse_mode(mode, &o, &s)) { errno = EINVAL; bad_param(); return NULL; }
	int fd = fd_open(name, o, share, 0x180);
	if (fd < 0) return NULL;
	if (f) {
		memset(f, 0, sizeof *f);
		f->file = fd;
		f->flag = s | S_USED;
		return f;
	}
	if (!(f = stream_new(fd, s))) { _close(fd); return NULL; }
	stream_unlock(f);
	return f;
}

static int close_stream(FILE_ *f)               /* the slot is still taken afterwards */
{
	int r = 0;
	if (f->flag & (S_READ | S_WRITE | S_RW)) {
		r = stream_flush(f);
		if (f->flag & S_MYBUF) free(f->base);
		if (_close(f->file) < 0) r = EOF_;
		if (f->tmpname) { WTMP(w, f->tmpname); DeleteFileW(w.s); free(f->tmpname); }
	}
	memset(f, 0, sizeof *f);
	f->flag = S_USED;
	f->file = -1;
	return r;
}
static int close_nolock(FILE_ *f) { int r = close_stream(f); f->flag = 0; return r; }

EXPORT int __cdecl fclose(FILE_ *f)
{
	NEED(f, EOF_);
	if (f->flag & S_STR) { f->flag = 0; return EOF_; }
	stream_lock(f);
	int r = close_nolock(f);
	stream_unlock(f);
	return r;
}
EXPORT int __cdecl _fclose_nolock(FILE_ *f) { NEED(f, EOF_); return close_nolock(f); }

#define MODE(name, m) WCHAR name[64]; do { int i_ = 0; for (const char *m_ = (m); m_ && *m_ && i_ < 63; ) name[i_++] = (BYTE)*m_++; name[i_] = 0; } while (0)

EXPORT FILE_ *__cdecl _wfsopen(const WCHAR *name, const WCHAR *mode, int share)
{
	NEED(name && mode && *mode, NULL);
	if (!*name) { errno = EINVAL; return NULL; }
	return open_stream(name, mode, share, NULL);
}
EXPORT FILE_ *__cdecl _wfopen(const WCHAR *name, const WCHAR *mode) { return _wfsopen(name, mode, 0x40); }
EXPORT FILE_ *__cdecl _fsopen(const char *name, const char *mode, int share)
{
	NEED(name && mode && *mode, NULL);
	WTMP(w, name);
	MODE(m, mode);
	return _wfsopen(w.s, m, share);
}
EXPORT FILE_ *__cdecl fopen(const char *name, const char *mode) { return _fsopen(name, mode, 0x40); }
EXPORT int __cdecl fopen_s(FILE_ **out, const char *name, const char *mode)
{
	NEED(out && name && mode, EINVAL);
	return (*out = _fsopen(name, mode, 0x80)) ? 0 : errno;
}
EXPORT int __cdecl _wfopen_s(FILE_ **out, const WCHAR *name, const WCHAR *mode)
{
	NEED(out && name && mode, EINVAL);
	return (*out = _wfsopen(name, mode, 0x80)) ? 0 : errno;
}

EXPORT FILE_ *__cdecl _wfdopen(int fd, const WCHAR *mode)
{
	int o, s;
	struct fd *d;
	NEED(mode && parse_mode(mode, &o, &s), NULL);
	if (!(d = fd_get(fd))) return NULL;
	if (o & O_APPEND_) d->flags |= FD_APPEND;
	if (o & O_BINARY_) d->flags &= ~FD_TEXT;
	if (o & O_TEXT_) d->flags |= FD_TEXT;
	fd_put(d);
	FILE_ *f = stream_new(fd, s);
	if (f) stream_unlock(f);
	return f;
}
EXPORT FILE_ *__cdecl _fdopen(int fd, const char *mode) { NEED(mode, NULL); MODE(m, mode); return _wfdopen(fd, m); }

static FILE_ *reopen(const WCHAR *name, const WCHAR *mode, FILE_ *f, int share)
{
	NEED(name && mode && f, NULL);
	stream_lock(f);
	int keep = f->file;
	close_stream(f);
	FILE_ *r = open_stream(name, mode, share, f);
	/* stdout stays number 1 also when a lower number was free */
	if (r && keep >= 0 && keep < 3 && f->file != keep && !_dup2(f->file, keep)) { _close(f->file); f->file = keep; }
	if (!r) f->flag = 0;
	stream_unlock(f);
	return r;
}
EXPORT FILE_ *__cdecl _wfreopen(const WCHAR *name, const WCHAR *mode, FILE_ *f) { return reopen(name, mode, f, 0x40); }
EXPORT FILE_ *__cdecl freopen(const char *name, const char *mode, FILE_ *f) { WTMP(w, name); MODE(m, mode); return reopen(w.s, m, f, 0x40); }
EXPORT int __cdecl freopen_s(FILE_ **out, const char *name, const char *mode, FILE_ *f)
{
	NEED(out && name && mode && f, EINVAL);
	WTMP(w, name);
	MODE(m, mode);
	return (*out = reopen(w.s, m, f, 0x80)) ? 0 : errno;
}
EXPORT int __cdecl _wfreopen_s(FILE_ **out, const WCHAR *name, const WCHAR *mode, FILE_ *f)
{
	NEED(out && name && mode && f, EINVAL);
	return (*out = reopen(name, mode, f, 0x80)) ? 0 : errno;
}

/* ---- all of them ------------------------------------------------------------------------------------------------ */

/* what: 1 flush the ones that are written, 2 close all but the first three; returns how many */
static int all_streams(int what, BOOL ending)
{
	int n = 0;
	lock(LOCK_STREAMS);
	for (int i = 0; i < IOBS + g_nmore; i++) {
		FILE_ *f = i < IOBS ? &g_iob[i] : &g_more[i - IOBS]->f;
		if (!(f->flag & S_USED) || (what == 2 && i < 3)) continue;
		/* at the end of the process the other threads are gone, maybe with a lock */
		if (ending) { if (!try_lock(f)) continue; } else stream_lock(f);
		if (what == 2) { if (close_nolock(f) != EOF_) n++; }
		else { if ((f->flag & S_WRITE)) stream_flush(f); n++; }
		stream_unlock(f);
	}
	unlock(LOCK_STREAMS);
	return n;
}
EXPORT int __cdecl _flushall(void) { return all_streams(1, FALSE); }
EXPORT int __cdecl _fcloseall(void) { return all_streams(2, FALSE); }
void stdio_end(void) { if (TryEnterCriticalSection(&g_lock[LOCK_STREAMS])) { all_streams(1, TRUE); unlock(LOCK_STREAMS); } }

static int flush_nolock(FILE_ *f)
{
	if (stream_flush(f)) return EOF_;
	return (f->flag & S_COMMIT) && _commit(f->file) ? EOF_ : 0;
}
EXPORT int __cdecl _fflush_nolock(FILE_ *f) { if (!f) { _flushall(); return 0; } return flush_nolock(f); }
EXPORT int __cdecl fflush(FILE_ *f)
{
	if (!f) { _flushall(); return 0; }
	stream_lock(f);
	int r = flush_nolock(f);
	stream_unlock(f);
	return r;
}

/* ---- position ------------------------------------------------------------------------------------------------------- */

/*
 * Text mode: how many bytes of the file belong to the `used` first bytes of
 * the buffer. They are read again and translated in the same way.
 */
static LONG64 raw_used(FILE_ *f, struct fd *d, LONG64 start, int used)
{
	int n = d->raw, i = 0;
	DWORD got = 0;
	char *b = malloc(n + 1);
	LARGE_INTEGER at = { .QuadPart = start }, end = { .QuadPart = start + n };
	(void)f;
	if (!b) return -1;
	if (!SetFilePointerEx(d->h, at, NULL, FILE_BEGIN) || !ReadFile(d->h, b, n, &got, NULL) || (int)got != n) got = 0;
	SetFilePointerEx(d->h, end, NULL, FILE_BEGIN);
	while (used > 0 && i < (int)got) {
		if (d->mode == TEXT_UTF16) {
			if (b[i] == '\r' && !b[i + 1] && i + 3 < (int)got && b[i + 2] == '\n' && !b[i + 3]) i += 2;
			i += 2;
			used -= 2;
			continue;
		}
		if (b[i] == '\r' && i + 1 < (int)got && b[i + 1] == '\n') i++;
		BYTE c = b[i];
		if (d->mode == TEXT_UTF8) { i += c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : c >= 0xc0 ? 2 : 1; used -= c >= 0xf0 ? 4 : 2; }
		else { i++; used--; }
	}
	free(b);
	return got ? i : -1;
}

static LONG64 tell(FILE_ *f)
{
	struct fd *d = fd_at(f->file);
	int used = f->ptr - f->base;
	if (f->cnt < 0) f->cnt = 0;
	LONG64 at = _lseeki64(f->file, 0, 1);
	if (at < 0 || !d) return -1;
	if (!(f->flag & (S_MYBUF | S_USERBUF | S_NOBUF)) || !(f->flag & (S_READ | S_WRITE))) return at - ((f->flag & S_READ) ? f->cnt : 0);
	if (f->flag & S_WRITE) {
		if ((d->flags & FD_APPEND) && used) at = _filelengthi64(f->file);
		if (!(d->flags & FD_TEXT)) return at + used;
		if (d->mode == TEXT_UTF8) used = WideCharToMultiByte(CP_UTF8, 0, (WCHAR *)f->base, used / 2, NULL, 0, NULL, NULL);
		for (char *p = f->base; p < f->ptr; p++) if (*p == '\n' && (d->mode == TEXT_ANSI || (!((p - f->base) & 1) && !p[1]))) at += d->mode == TEXT_UTF16 ? 2 : 1;
		return at + used;
	}
	/* everything was read, or every byte of the buffer is one of the file */
	if (!f->cnt) return at;
	if (!(d->flags & FD_TEXT) || (d->mode != TEXT_UTF8 && d->raw == used + f->cnt)) return at - f->cnt;
	LONG64 n = raw_used(f, d, at - d->raw, used);
	return n < 0 ? at - f->cnt : at - d->raw + n;
}

static int seek(FILE_ *f, LONG64 off, int how)
{
	if (!(f->flag & S_USED)) return fail(EINVAL);
	f->flag &= ~S_EOF;
	struct fd *d = fd_at(f->file);
	if (how == 1) { LONG64 at = tell(f); if (at < 0) return -1; off += at; how = 0; }
	/* a place that is in the buffer needs no reading */
	if (how == 0 && (f->flag & S_READ) && !(f->flag & S_RW) && f->cnt > 0 && d && !(d->flags & (FD_TEXT | FD_EOF))) {
		LONG64 end = _lseeki64(f->file, 0, 1), have = f->ptr - f->base + f->cnt;
		if (off <= end && off >= end - have && end >= 0) {
			f->ptr = f->base + (off - (end - have));
			f->cnt = end - off;
			return 0;
		}
	}
	if ((f->flag & S_WRITE) && stream_flush(f)) return -1;
	f->ptr = f->base;
	f->cnt = 0;
	if (f->flag & S_RW) f->flag &= ~(S_READ | S_WRITE);
	return _lseeki64(f->file, off, how) < 0 ? -1 : 0;
}

EXPORT int __cdecl _fseeki64_nolock(FILE_ *f, LONG64 off, int how) { NEED(f && how >= 0 && how <= 2, -1); return seek(f, off, how); }
EXPORT int __cdecl _fseeki64(FILE_ *f, LONG64 off, int how)
{
	NEED(f && how >= 0 && how <= 2, -1);
	stream_lock(f);
	int r = seek(f, off, how);
	stream_unlock(f);
	return r;
}
EXPORT int __cdecl fseek(FILE_ *f, LONG off, int how) { return _fseeki64(f, off, how); }
EXPORT int __cdecl _fseek_nolock(FILE_ *f, LONG off, int how) { return _fseeki64_nolock(f, off, how); }
EXPORT LONG64 __cdecl _ftelli64_nolock(FILE_ *f) { NEED(f, -1); return tell(f); }
EXPORT LONG64 __cdecl _ftelli64(FILE_ *f)
{
	NEED(f, -1);
	stream_lock(f);
	LONG64 r = tell(f);
	stream_unlock(f);
	return r;
}
EXPORT LONG __cdecl ftell(FILE_ *f) { LONG64 r = _ftelli64(f); return r > LONG_MAX ? fail(EINVAL) : (LONG)r; }
EXPORT LONG __cdecl _ftell_nolock(FILE_ *f) { LONG64 r = _ftelli64_nolock(f); return r > LONG_MAX ? fail(EINVAL) : (LONG)r; }
EXPORT int __cdecl fgetpos(FILE_ *f, LONG64 *at) { NEED(f && at, -1); return (*at = _ftelli64(f)) < 0 ? -1 : 0; }
EXPORT int __cdecl fsetpos(FILE_ *f, const LONG64 *at) { NEED(f && at, -1); return _fseeki64(f, *at, 0); }
EXPORT void __cdecl rewind(FILE_ *f) { if (!f) { errno = EINVAL; bad_param(); return; } stream_lock(f); seek(f, 0, 0); f->flag &= ~(S_ERR | S_EOF); stream_unlock(f); }

/* ---- characters, lines, blocks ------------------------------------------------------------------------------------------ */

#define LOCKED(type, call) stream_lock(f); type r = call; stream_unlock(f); return r

EXPORT int __cdecl fgetc(FILE_ *f) { NEED(f, EOF_); LOCKED(int, get_byte(f)); }
EXPORT int __cdecl fputc(int c, FILE_ *f) { NEED(f, EOF_); LOCKED(int, put_byte(c, f)); }
EXPORT int __cdecl ungetc(int c, FILE_ *f) { NEED(f, EOF_); LOCKED(int, unget_byte(c, f)); }
EXPORT int __cdecl _fgetc_nolock(FILE_ *f) { return get_byte(f); }
EXPORT int __cdecl _fputc_nolock(int c, FILE_ *f) { return put_byte(c, f); }
EXPORT int __cdecl _ungetc_nolock(int c, FILE_ *f) { return unget_byte(c, f); }
EXPORT int __cdecl getchar(void) { return fgetc(&g_iob[0]); }
EXPORT int __cdecl putchar(int c) { return fputc(c, &g_iob[1]); }
EXPORT int __cdecl _fgetchar(void) { return fgetc(&g_iob[0]); }
EXPORT int __cdecl _fputchar(int c) { return fputc(c, &g_iob[1]); }
EXPORT WCHAR __cdecl fgetwc(FILE_ *f) { NEED(f, WEOF_); LOCKED(WCHAR, get_wide(f)); }
EXPORT WCHAR __cdecl fputwc(WCHAR c, FILE_ *f) { NEED(f, WEOF_); LOCKED(WCHAR, put_wide(c, f)); }
EXPORT WCHAR __cdecl ungetwc(WCHAR c, FILE_ *f) { NEED(f, WEOF_); LOCKED(WCHAR, unget_wide(c, f)); }
EXPORT WCHAR __cdecl _fgetwc_nolock(FILE_ *f) { return get_wide(f); }
EXPORT WCHAR __cdecl _fputwc_nolock(WCHAR c, FILE_ *f) { return put_wide(c, f); }
EXPORT WCHAR __cdecl _ungetwc_nolock(WCHAR c, FILE_ *f) { return unget_wide(c, f); }
EXPORT WCHAR __cdecl getwchar(void) { return fgetwc(&g_iob[0]); }
EXPORT WCHAR __cdecl putwchar(WCHAR c) { return fputwc(c, &g_iob[1]); }
EXPORT WCHAR __cdecl _fgetwchar(void) { return fgetwc(&g_iob[0]); }
EXPORT WCHAR __cdecl _fputwchar(WCHAR c) { return fputwc(c, &g_iob[1]); }

EXPORT int __cdecl _getw(FILE_ *f) { int v; NEED(f, EOF_); LOCKED(int, get_bytes(&v, sizeof v, f) == sizeof v ? v : EOF_); }
EXPORT int __cdecl _putw(int v, FILE_ *f) { NEED(f, EOF_); LOCKED(int, put_bytes(&v, sizeof v, f) == sizeof v ? v : EOF_); }

EXPORT char *__cdecl fgets(char *b, int n, FILE_ *f)
{
	NEED(f && (b || !n) && n >= 0, NULL);
	if (!n) return NULL;
	char *p = b;
	stream_lock(f);
	for (n--; n > 0; ) {
		if (f->cnt > 0 && (f->flag & S_READ)) {
			int k = n < f->cnt ? n : f->cnt;
			char *nl = memchr(f->ptr, '\n', k);
			if (nl) k = nl - f->ptr + 1;
			memcpy(p, f->ptr, k);
			f->ptr += k;
			f->cnt -= k;
			p += k;
			n -= k;
			if (nl) break;
			continue;
		}
		int c = _filbuf(f);
		if (c == EOF_) { if (p == b || (f->flag & S_ERR)) p = NULL; break; }
		*p++ = c;
		n--;
		if (c == '\n') break;
	}
	stream_unlock(f);
	if (!p) return NULL;
	*p = 0;
	return b;
}
EXPORT WCHAR *__cdecl fgetws(WCHAR *b, int n, FILE_ *f)
{
	NEED(f && (b || !n) && n >= 0, NULL);
	if (!n) return NULL;
	WCHAR *p = b;
	stream_lock(f);
	while (--n > 0) {
		WCHAR c = get_wide(f);
		if (c == WEOF_) { if (p == b) p = NULL; break; }
		*p++ = c;
		if (c == '\n') break;
	}
	stream_unlock(f);
	if (!p) return NULL;
	*p = 0;
	return b;
}
EXPORT char *__cdecl gets_s(char *b, SIZE_T n)
{
	NEED(b && n, NULL);
	FILE_ *f = &g_iob[0];
	SIZE_T k = 0;
	int c;
	stream_lock(f);
	while ((c = get_byte(f)) != EOF_ && c != '\n') if (k < n) b[k++] = c;
	stream_unlock(f);
	if (k >= n) { *b = 0; errno = ERANGE; bad_param(); return NULL; }
	b[k] = 0;
	return c == EOF_ && !k ? NULL : b;
}
EXPORT char *__cdecl gets(char *b) { return gets_s(b, INT_MAX); }
EXPORT WCHAR *__cdecl _getws_s(WCHAR *b, SIZE_T n)
{
	NEED(b && n, NULL);
	FILE_ *f = &g_iob[0];
	SIZE_T k = 0;
	WCHAR c;
	stream_lock(f);
	while ((c = get_wide(f)) != WEOF_ && c != '\n') if (k < n) b[k++] = c;
	stream_unlock(f);
	if (k >= n) { *b = 0; errno = ERANGE; bad_param(); return NULL; }
	b[k] = 0;
	return c == WEOF_ && !k ? NULL : b;
}
EXPORT WCHAR *__cdecl _getws(WCHAR *b) { return _getws_s(b, INT_MAX); }

EXPORT int __cdecl fputs(const char *s, FILE_ *f)
{
	NEED(s && f, EOF_);
	SIZE_T n = strlen(s);
	LOCKED(int, put_bytes(s, n, f) == n ? 0 : EOF_);
}
EXPORT int __cdecl puts(const char *s)
{
	NEED(s, EOF_);
	FILE_ *f = &g_iob[1];
	SIZE_T n = strlen(s);
	char b[512];
	/* one write for a terminal, not two */
	if (n < sizeof b) { memcpy(b, s, n); b[n] = '\n'; LOCKED(int, put_bytes(b, n + 1, f) == n + 1 ? 0 : EOF_); }
	LOCKED(int, put_bytes(s, n, f) == n && put_byte('\n', f) != EOF_ ? 0 : EOF_);
}
EXPORT int __cdecl fputws(const WCHAR *s, FILE_ *f) { NEED(s && f, EOF_); LOCKED(int, put_wides(s, wcslen(s), f) ? 0 : EOF_); }
EXPORT int __cdecl _putws(const WCHAR *s)
{
	NEED(s, EOF_);
	FILE_ *f = &g_iob[1];
	LOCKED(int, put_wides(s, wcslen(s), f) && put_wides(L"\n", 1, f) ? 0 : EOF_);
}

EXPORT SIZE_T __cdecl _fread_nolock(void *b, SIZE_T size, SIZE_T n, FILE_ *f)
{
	SIZE_T all;
	if (!size || !n) return 0;
	NEED(b && f && !__builtin_mul_overflow(size, n, &all), 0);
	return get_bytes(b, all, f) / size;
}
EXPORT SIZE_T __cdecl fread(void *b, SIZE_T size, SIZE_T n, FILE_ *f)
{
	if (!size || !n) return 0;
	NEED(f, 0);
	LOCKED(SIZE_T, _fread_nolock(b, size, n, f));
}
EXPORT SIZE_T __cdecl fread_s(void *b, SIZE_T room, SIZE_T size, SIZE_T n, FILE_ *f)
{
	if (!size || !n) return 0;
	NEED(b && f && n <= ~(SIZE_T)0 / size, 0);
	if (size * n > room) { memset(b, 0, room); errno = ERANGE; bad_param(); return 0; }
	return fread(b, size, n, f);
}
EXPORT SIZE_T __cdecl _fread_nolock_s(void *b, SIZE_T room, SIZE_T size, SIZE_T n, FILE_ *f) { NEED(!size || n <= room / size, 0); return _fread_nolock(b, size, n, f); }
EXPORT SIZE_T __cdecl _fwrite_nolock(const void *b, SIZE_T size, SIZE_T n, FILE_ *f)
{
	SIZE_T all;
	if (!size || !n) return 0;
	NEED(b && f && !__builtin_mul_overflow(size, n, &all), 0);
	return put_bytes(b, all, f) / size;
}
EXPORT SIZE_T __cdecl fwrite(const void *b, SIZE_T size, SIZE_T n, FILE_ *f)
{
	if (!size || !n) return 0;
	NEED(f, 0);
	LOCKED(SIZE_T, _fwrite_nolock(b, size, n, f));
}

/* ---- state ------------------------------------------------------------------------------------------------------------------- */

EXPORT int __cdecl feof(FILE_ *f) { NEED(f, 0); return f->flag & S_EOF; }
EXPORT int __cdecl ferror(FILE_ *f) { NEED(f, 0); return f->flag & S_ERR; }
EXPORT int __cdecl clearerr_s(FILE_ *f)
{
	NEED(f, EINVAL);
	stream_lock(f);
	f->flag &= ~(S_ERR | S_EOF);
	struct fd *d = fd_at(f->file);
	if (d) d->flags &= ~FD_EOF;
	stream_unlock(f);
	return 0;
}
EXPORT void __cdecl clearerr(FILE_ *f) { clearerr_s(f); }
EXPORT int __cdecl _fileno(FILE_ *f)
{
	NEED(f, -1);
	struct fd *d = fd_at(f->file);
	return f->file < 3 && d && d->h == (HANDLE)(LONG_PTR)-2 ? -2 : f->file;
}
EXPORT int __cdecl setvbuf(FILE_ *f, char *b, int mode, SIZE_T n)
{
	NEED(f && (mode == 0 || mode == S_STR || mode == S_NOBUF) && (mode == S_NOBUF || (n >= 2 && n <= INT_MAX)), -1);
	stream_lock(f);
	stream_flush(f);
	if (f->flag & S_MYBUF) free(f->base);
	f->flag &= ~(S_MYBUF | S_USERBUF | S_NOBUF | S_SETVBUF);
	n &= ~(SIZE_T)1;
	int r = 0;
	if (mode == S_NOBUF) { f->flag |= S_NOBUF; f->base = (char *)&f->charbuf; f->bufsiz = 2; }
	else {
		f->flag |= b ? S_USERBUF | S_SETVBUF : S_MYBUF | S_SETVBUF;
		if (!b && !(b = malloc(n))) { f->flag &= ~(S_MYBUF | S_SETVBUF); r = -1; }
		f->base = b;
		f->bufsiz = b ? n : 0;
	}
	f->ptr = f->base;
	f->cnt = 0;
	stream_unlock(f);
	return r;
}
EXPORT void __cdecl setbuf(FILE_ *f, char *b) { setvbuf(f, b, b ? 0 : S_NOBUF, 512); }
EXPORT int __cdecl _get_stream_buffer_pointers(FILE_ *f, char ***base, char ***ptr, int **cnt)
{
	NEED(f, EINVAL);
	if (base) *base = &f->base;
	if (ptr) *ptr = &f->ptr;
	if (cnt) *cnt = &f->cnt;
	return 0;
}
EXPORT int __cdecl _getmaxstdio(void) { return g_max; }
EXPORT int __cdecl _setmaxstdio(int n) { NEED(n >= IOBS && n <= FDS_MAX, -1); return g_max = n; }

/* ---- temporary files --------------------------------------------------------------------------------------------------------------- */

static LONG g_tmp;

/* DIR\PREFIXpid.n, a name nobody has yet */
static BOOL tmp_name(const WCHAR *dir, const WCHAR *prefix, WCHAR *out, SIZE_T max)
{
	static const char d[] = "0123456789abcdefghijklmnopqrstuv";
	SIZE_T n = wcslen(dir), p = wcslen(prefix);
	if (n + p + 20 > max) return FALSE;
	for (int tries = 0; tries < 100000; tries++) {
		WCHAR *q = out + n;
		memcpy(out, dir, n * 2);
		if (n && q[-1] != '\\' && q[-1] != '/') *q++ = '\\';
		memcpy(q, prefix, p * 2);
		q += p;
		for (ULONG v = GetCurrentProcessId(); v; v >>= 5) *q++ = d[v & 31];
		*q++ = '.';
		ULONG v = InterlockedIncrement(&g_tmp) - 1;
		do *q++ = d[v & 31]; while (v >>= 5);
		*q = 0;
		if (GetFileAttributesW(out) == INVALID_FILE_ATTRIBUTES) return TRUE;
	}
	errno = EEXIST;
	return FALSE;
}

EXPORT int __cdecl _wtmpnam_s(WCHAR *b, SIZE_T n)
{
	WCHAR dir[MAX_PATH + 1], t[MAX_PATH + 40];
	NEED(b && n, EINVAL);
#ifdef MSVCRT
	/* L_tmpnam of the old headers is 14: "\\sPPPPP.NNN" in the root of the drive, no room for a directory */
	static LONG turn;
	static const char digit[] = "0123456789abcdefghijklmnopqrstuv";
	(void)dir;
	for (int i = 0; i < 32768; i++) {
		ULONG id = GetCurrentProcessId() ^ GetTickCount() << 9, k = InterlockedIncrement(&turn) & 0x7fff;
		int at = 0;
		t[at++] = '\\';
		t[at++] = 's';
		for (int d = 20; d >= 0; d -= 5) t[at++] = digit[id >> d & 31];
		t[at++] = '.';
		for (int d = 10; d >= 0; d -= 5) t[at++] = digit[k >> d & 31];
		t[at] = 0;
		if (GetFileAttributesW(t) == INVALID_FILE_ATTRIBUTES) break;
	}
	if (wcslen(t) >= n) { *b = 0; return errno = ERANGE; }
#else
	GetTempPathW(COUNT(dir), dir);
	if (!tmp_name(dir, L"s", t, COUNT(t)) || wcslen(t) >= n) { *b = 0; return errno = ERANGE; }
#endif
	wcscpy(b, t);
	return 0;
}
EXPORT WCHAR *__cdecl _wtmpnam(WCHAR *b)
{
	struct ptd *p = ptd();
	WCHAR t[MAX_PATH + 40];
	if (_wtmpnam_s(t, COUNT(t)) || (!b && wcslen(t) >= COUNT(p->wtext))) return NULL;
	return wcscpy(b ? b : p->wtext, t);
}
EXPORT int __cdecl tmpnam_s(char *b, SIZE_T n)
{
	WCHAR t[MAX_PATH + 40];
	NEED(b && n, EINVAL);
	*b = 0;
	int e = _wtmpnam_s(t, COUNT(t));
	return e ? e : (errno = narrow_to(b, n, t));
}
EXPORT char *__cdecl tmpnam(char *b) { struct ptd *p = ptd(); return tmpnam_s(b ? b : p->text, b ? MAX_PATH : sizeof p->text) ? NULL : b ? b : p->text; }

EXPORT WCHAR *__cdecl _wtempnam(const WCHAR *dir, const WCHAR *prefix)
{
	WCHAR t[MAX_PATH + 1], out[1024];
	const WCHAR *e = _wgetenv(L"TMP");
	DWORD a = e ? GetFileAttributesW(e) : INVALID_FILE_ATTRIBUTES;
	if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) dir = e;
	a = dir ? GetFileAttributesW(dir) : INVALID_FILE_ATTRIBUTES;
	if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) { GetTempPathW(COUNT(t), t); dir = t; }
	return tmp_name(dir, prefix ? prefix : L"", out, COUNT(out)) ? wdup(out) : NULL;
}
EXPORT char *__cdecl _tempnam(const char *dir, const char *prefix)
{
	WTMP(a, dir);
	WTMP(b, prefix);
	WCHAR *w = _wtempnam(a.s, b.s);
	char *r = w ? narrow(w) : NULL;
	free(w);
	return r;
}

EXPORT int __cdecl tmpfile_s(FILE_ **out)
{
	WCHAR dir[MAX_PATH + 1], t[MAX_PATH + 40];
	NEED(out, EINVAL);
	*out = NULL;
	GetTempPathW(COUNT(dir), dir);
	for (int tries = 0; tries < 100; tries++) {
		if (!tmp_name(dir, L"t", t, COUNT(t))) return errno;
		int fd = fd_open(t, O_CREAT_ | O_EXCL_ | O_RDWR_ | O_BINARY_ | O_TEMPORARY_ | O_NOINHERIT_, 0x40, 0x180);
		if (fd < 0 && errno == EEXIST) continue;
		if (fd < 0) return errno;
		if ((*out = stream_new(fd, S_RW))) { stream_unlock(*out); return 0; }
		_close(fd);
		return errno;
	}
	return errno;
}
EXPORT FILE_ *__cdecl tmpfile(void) { FILE_ *f; return tmpfile_s(&f) ? NULL : f; }
EXPORT int __cdecl _rmtmp(void)
{
	int n = 0;
	/* they carry O_TEMPORARY: closing removes them */
	for (int i = 3; i < IOBS; i++) if ((g_iob[i].flag & S_USED) && g_iob[i].tmpname) { fclose(&g_iob[i]); n++; }
	return n;
}

void stdio_init(void)
{
	for (int i = 0; i < 3; i++) {
		g_iob[i].file = i;
		g_iob[i].flag = S_USED | (i ? S_WRITE : S_READ);
	}
	g_iob[2].flag |= S_NOBUF;
	g_iob[2].base = g_iob[2].ptr = (char *)&g_iob[2].charbuf;
	g_iob[2].bufsiz = 2;
}
