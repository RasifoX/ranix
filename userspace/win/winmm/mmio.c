/* SPDX-License-Identifier: EUPL-1.2 */
/* mmio.c: files made of chunks (RIFF), on disk or in memory, with a buffer of their own */
#include "mm.h"

/*
 * MMIOINFO is what the program sees. pchBuffer..pchEndWrite is the piece of the
 * file at lBufOffset; pchNext is where the next read or write goes.
 */
struct io { MMIOINFO i; HANDLE f; BOOL own; };
#define IO(h) ((struct io *)(h))
static BOOL bad(HMMIO h) { return !h || IO(h)->i.hmmio != h; }

struct proc { FOURCC cc; LPMMIOPROC p; DWORD tid; };
static struct proc procs[16];

static LRESULT CALLBACK file_proc(LPSTR info, UINT m, LPARAM a, LPARAM b)
{
	struct io *o = CONTAINING_RECORD(info, struct io, i);
	DWORD n = 0;
	switch (m) {
	case MMIOM_OPEN: {
		const WCHAR *name = (const WCHAR *)a;
		DWORD fl = o->i.dwFlags, acc = fl & MMIO_READWRITE ? GENERIC_READ | GENERIC_WRITE : fl & MMIO_WRITE ? GENERIC_WRITE : GENERIC_READ;
		DWORD sh = (fl & 0x70) == MMIO_EXCLUSIVE ? 0 : (fl & 0x70) == MMIO_DENYWRITE ? FILE_SHARE_READ : (fl & 0x70) == MMIO_DENYREAD ? FILE_SHARE_WRITE : FILE_SHARE_READ | FILE_SHARE_WRITE;
		if (o->i.adwInfo[0] && !name) { o->f = (HANDLE)(ULONG_PTR)o->i.adwInfo[0]; return MMSYSERR_NOERROR; }
		o->f = CreateFileW(name, acc, sh, NULL, fl & MMIO_CREATE ? CREATE_ALWAYS : OPEN_EXISTING, 0, NULL);
		if (o->f != INVALID_HANDLE_VALUE) { o->i.adwInfo[0] = (DWORD)(ULONG_PTR)o->f; return MMSYSERR_NOERROR; }
		switch (GetLastError()) { case ERROR_FILE_NOT_FOUND: return MMIOERR_FILENOTFOUND; case ERROR_PATH_NOT_FOUND: return MMIOERR_PATHNOTFOUND; case ERROR_ACCESS_DENIED: return MMIOERR_ACCESSDENIED; case ERROR_SHARING_VIOLATION: return MMIOERR_SHARINGVIOLATION; }
		return MMIOERR_CANNOTOPEN;
	}
	case MMIOM_CLOSE: if (!(a & MMIO_FHOPEN)) CloseHandle(o->f); return MMSYSERR_NOERROR;
	case MMIOM_READ: if (!ReadFile(o->f, (void *)a, (DWORD)b, &n, NULL)) return -1; o->i.lDiskOffset += (LONG)n; return (LRESULT)n;
	case MMIOM_WRITE: case MMIOM_WRITEFLUSH: if (!WriteFile(o->f, (void *)a, (DWORD)b, &n, NULL)) return -1; o->i.lDiskOffset += (LONG)n; return (LRESULT)n;
	case MMIOM_SEEK: { DWORD p = SetFilePointer(o->f, (LONG)a, NULL, (DWORD)b); if (p == INVALID_SET_FILE_POINTER) return -1; o->i.lDiskOffset = (LONG)p; return (LRESULT)p; }
	}
	return MMSYSERR_INVALPARAM;
}
static LRESULT CALLBACK mem_proc(LPSTR info, UINT m, LPARAM a, LPARAM b) { UNUSED(info); UNUSED(b); return m == MMIOM_OPEN || m == MMIOM_CLOSE ? MMSYSERR_NOERROR : m == MMIOM_SEEK ? a : m == MMIOM_READ || m == MMIOM_WRITE || m == MMIOM_WRITEFLUSH ? 0 : MMSYSERR_INVALPARAM; }
static LRESULT call(struct io *o, UINT m, LPARAM a, LPARAM b) { return o->i.pIOProc((LPSTR)&o->i, m, a, b); }
static LONG where(const struct io *o) { return o->i.lBufOffset + (LONG)(o->i.pchNext - o->i.pchBuffer); }

/* what was written into the buffer goes to the file */
static MMRESULT flush(struct io *o, UINT how)
{
	if (!(o->i.dwFlags & MMIO_DIRTY) || o->i.fccIOProc == FOURCC_MEM) return MMSYSERR_NOERROR;
	LONG n = (LONG)(o->i.pchEndRead - o->i.pchBuffer);
	if (o->i.lDiskOffset != o->i.lBufOffset && call(o, MMIOM_SEEK, o->i.lBufOffset, SEEK_SET) == -1) return MMIOERR_CANNOTSEEK;
	if (call(o, how & MMIO_EMPTYBUF ? MMIOM_WRITEFLUSH : MMIOM_WRITE, (LPARAM)o->i.pchBuffer, n) != n) return MMIOERR_CANNOTWRITE;
	o->i.dwFlags &= ~(DWORD)MMIO_DIRTY;
	return MMSYSERR_NOERROR;
}
static void empty_at(struct io *o, LONG at) { o->i.lBufOffset = at; o->i.pchNext = o->i.pchEndRead = o->i.pchBuffer; o->i.pchEndWrite = o->i.pchBuffer + o->i.cchBuffer; }
static LPMMIOPROC find_proc(FOURCC cc)
{
	if (cc == FOURCC_DOS) return file_proc;
	if (cc == FOURCC_MEM) return mem_proc;
	for (int i = 0; i < COUNT(procs); i++) if (procs[i].p && procs[i].cc == cc) return procs[i].p;
	return NULL;
}
EXPORT FOURCC WINAPI mmioStringToFOURCCA(LPCSTR s, UINT f)
{
	char c[4] = { ' ', ' ', ' ', ' ' };
	for (int i = 0; i < 4 && s[i]; i++) c[i] = f & MMIO_TOUPPER && s[i] >= 'a' && s[i] <= 'z' ? (char)(s[i] - 32) : s[i];
	return mmioFOURCC(c[0], c[1], c[2], c[3]);
}
EXPORT FOURCC WINAPI mmioStringToFOURCCW(LPCWSTR s, UINT f) { char c[5] = { 0 }; for (int i = 0; i < 4 && s[i]; i++) c[i] = (char)s[i]; return mmioStringToFOURCCA(c, f); }
EXPORT LPMMIOPROC WINAPI mmioInstallIOProcA(FOURCC cc, LPMMIOPROC p, DWORD f)
{
	if (f & MMIO_FINDPROC) return find_proc(cc);
	for (int i = 0; i < COUNT(procs); i++) {
		if (f & MMIO_REMOVEPROC) { if (procs[i].p && procs[i].cc == cc) { LPMMIOPROC o = procs[i].p; procs[i].p = NULL; return o; } }
		else if (!procs[i].p) { procs[i].cc = cc; procs[i].p = p; return p; }
	}
	return NULL;
}
EXPORT LPMMIOPROC WINAPI mmioInstallIOProcW(FOURCC cc, LPMMIOPROC p, DWORD f) { return mmioInstallIOProcA(cc, p, f); }

EXPORT HMMIO WINAPI mmioOpenW(LPWSTR name, LPMMIOINFO in, DWORD fl)
{
	WCHAR full[MAX_PATH];
	if (fl & (MMIO_PARSE | MMIO_EXIST)) {
		if (!name || !GetFullPathNameW(name, MAX_PATH, full, NULL)) return (HMMIO)FALSE;
		if (fl & MMIO_EXIST && GetFileAttributesW(full) == INVALID_FILE_ATTRIBUTES) return (HMMIO)FALSE;
		wcs_copy(name, full, 128);
		return (HMMIO)TRUE;
	}
	if (fl & MMIO_DELETE) return (HMMIO)(ULONG_PTR)(name && DeleteFileW(name));
	if (fl & MMIO_GETTEMP) { WCHAR d[MAX_PATH]; GetTempPathW(MAX_PATH, d); if (!GetTempFileNameW(d, L"sf", 0, full)) return (HMMIO)FALSE; wcs_copy(name, full, 128); return (HMMIO)TRUE; }
	struct io *o = mem_get(sizeof *o);
	if (!o) { if (in) in->wErrorRet = MMIOERR_OUTOFMEMORY; return NULL; }
	if (in) { o->i.fccIOProc = in->fccIOProc; o->i.pIOProc = in->pIOProc; o->i.pchBuffer = in->pchBuffer; o->i.cchBuffer = in->cchBuffer; memcpy(o->i.adwInfo, in->adwInfo, sizeof in->adwInfo); }
	else o->i.fccIOProc = 0;
	o->i.dwFlags = fl & ~(DWORD)(MMIO_ALLOCBUF | MMIO_CREATE) ;
	o->i.hmmio = (HMMIO)o;
	/* "archive.ext+element" names a procedure by the extension */
	if (!o->i.fccIOProc && !o->i.pIOProc) {
		o->i.fccIOProc = name ? FOURCC_DOS : in && !in->pchBuffer && in->adwInfo[0] ? FOURCC_DOS : FOURCC_MEM;
		const WCHAR *plus = name ? wcschr(name, '+') : NULL;
		if (plus) { const WCHAR *e = plus; while (e > name && *e != '.') e--; if (*e == '.') { FOURCC c = mmioStringToFOURCCW(e + 1, MMIO_TOUPPER); if (find_proc(c)) o->i.fccIOProc = c; } }
	}
	if (!o->i.pIOProc) o->i.pIOProc = find_proc(o->i.fccIOProc);
	if (!o->i.pIOProc) { if (in) in->wErrorRet = MMIOERR_FILENOTFOUND; mem_put(o); return NULL; }
	if (o->i.fccIOProc == FOURCC_MEM) {
		if (!o->i.pchBuffer) { if (!o->i.cchBuffer) o->i.cchBuffer = 8192; o->i.pchBuffer = (HPSTR)GlobalAlloc(GMEM_FIXED, (SIZE_T)o->i.cchBuffer); o->i.dwFlags |= MMIO_ALLOCBUF; if (!o->i.pchBuffer) { mem_put(o); return NULL; } }
		o->i.pchNext = o->i.pchBuffer;
		o->i.pchEndRead = o->i.pchBuffer + (fl & MMIO_CREATE ? 0 : o->i.cchBuffer);
		o->i.pchEndWrite = o->i.pchBuffer + o->i.cchBuffer;
	} else if (fl & MMIO_ALLOCBUF || o->i.pchBuffer) {
		if (!o->i.pchBuffer) { if (!o->i.cchBuffer) o->i.cchBuffer = MMIO_DEFAULTBUFFER; o->i.pchBuffer = (HPSTR)GlobalAlloc(GMEM_FIXED, (SIZE_T)o->i.cchBuffer); o->i.dwFlags |= MMIO_ALLOCBUF; }
		empty_at(o, 0);
	} else empty_at(o, 0);
	/* the procedure still wants to know about MMIO_CREATE */
	DWORD keep = o->i.dwFlags;
	o->i.dwFlags |= fl & MMIO_CREATE;
	MMRESULT r = (MMRESULT)call(o, MMIOM_OPEN, (LPARAM)name, 0);
	o->i.dwFlags = keep;
	if (in) in->wErrorRet = r;
	if (r) { if (keep & MMIO_ALLOCBUF) GlobalFree(o->i.pchBuffer); mem_put(o); return NULL; }
	return (HMMIO)o;
}
EXPORT HMMIO WINAPI mmioOpenA(LPSTR name, LPMMIOINFO in, DWORD fl)
{
	WCHAR w[MAX_PATH] = { 0 };
	if (name) MultiByteToWideChar(CP_ACP, 0, name, -1, w, MAX_PATH - 1);
	HMMIO h = mmioOpenW(name ? w : NULL, in, fl);
	if (h && name && fl & (MMIO_PARSE | MMIO_EXIST | MMIO_GETTEMP)) WideCharToMultiByte(CP_ACP, 0, w, -1, name, 128, NULL, NULL);
	return h;
}
EXPORT MMRESULT WINAPI mmioRenameW(LPCWSTR a, LPCWSTR b, LPCMMIOINFO i, DWORD f) { UNUSED(i); UNUSED(f); return MoveFileW(a, b) ? MMSYSERR_NOERROR : MMIOERR_FILENOTFOUND; }
EXPORT MMRESULT WINAPI mmioRenameA(LPCSTR a, LPCSTR b, LPCMMIOINFO i, DWORD f) { UNUSED(i); UNUSED(f); return MoveFileA(a, b) ? MMSYSERR_NOERROR : MMIOERR_FILENOTFOUND; }
EXPORT MMRESULT WINAPI mmioClose(HMMIO h, UINT f)
{
	if (bad(h)) return MMSYSERR_INVALHANDLE;
	struct io *o = IO(h);
	MMRESULT r = flush(o, 0);
	if (r) return r;
	r = (MMRESULT)call(o, MMIOM_CLOSE, f, 0);
	if (o->i.dwFlags & MMIO_ALLOCBUF) GlobalFree(o->i.pchBuffer);
	o->i.hmmio = NULL;
	mem_put(o);
	return r;
}
EXPORT MMRESULT WINAPI mmioFlush(HMMIO h, UINT f) { return bad(h) ? MMSYSERR_INVALHANDLE : flush(IO(h), f | MMIO_EMPTYBUF); }
EXPORT LRESULT WINAPI mmioSendMessage(HMMIO h, UINT m, LPARAM a, LPARAM b) { return bad(h) ? MMSYSERR_INVALHANDLE : call(IO(h), m, a, b); }
EXPORT MMRESULT WINAPI mmioGetInfo(HMMIO h, LPMMIOINFO i, UINT f) { UNUSED(f); if (bad(h)) return MMSYSERR_INVALHANDLE; if (!i) return MMSYSERR_INVALPARAM; *i = IO(h)->i; return MMSYSERR_NOERROR; }
EXPORT MMRESULT WINAPI mmioSetInfo(HMMIO h, LPCMMIOINFO i, UINT f)
{
	UNUSED(f);
	if (bad(h)) return MMSYSERR_INVALHANDLE;
	if (!i || i->pchNext < i->pchBuffer || i->pchNext > i->pchBuffer + i->cchBuffer) return MMSYSERR_INVALPARAM;
	IO(h)->i.pchNext = i->pchNext;
	IO(h)->i.pchEndRead = i->pchEndRead;
	/* written past what was read: the buffer is longer now */
	if (i->dwFlags & MMIO_DIRTY) { IO(h)->i.dwFlags |= MMIO_DIRTY; if (i->pchNext > i->pchEndRead) IO(h)->i.pchEndRead = i->pchNext; }
	return MMSYSERR_NOERROR;
}
EXPORT MMRESULT WINAPI mmioSetBuffer(HMMIO h, LPSTR b, LONG n, UINT f)
{
	UNUSED(f);
	if (bad(h)) return MMSYSERR_INVALHANDLE;
	struct io *o = IO(h);
	if (n < 0 || o->i.fccIOProc == FOURCC_MEM) return MMSYSERR_INVALPARAM;
	LONG at = where(o);
	MMRESULT r = flush(o, 0);
	if (r) return r;
	if (o->i.dwFlags & MMIO_ALLOCBUF) { GlobalFree(o->i.pchBuffer); o->i.dwFlags &= ~(DWORD)MMIO_ALLOCBUF; }
	if (n && !b) { b = (LPSTR)GlobalAlloc(GMEM_FIXED, (SIZE_T)n); if (!b) return MMIOERR_OUTOFMEMORY; o->i.dwFlags |= MMIO_ALLOCBUF; }
	o->i.pchBuffer = b;
	o->i.cchBuffer = n;
	empty_at(o, at);
	return MMSYSERR_NOERROR;
}
/* the next piece of the file into the buffer */
EXPORT MMRESULT WINAPI mmioAdvance(HMMIO h, LPMMIOINFO i, UINT f)
{
	if (bad(h)) return MMSYSERR_INVALHANDLE;
	struct io *o = IO(h);
	if (!o->i.cchBuffer) return MMIOERR_UNBUFFERED;
	if (i) { MMRESULT r = mmioSetInfo(h, i, 0); if (r) return r; }
	if (o->i.fccIOProc == FOURCC_MEM) {
		if (f != MMIO_WRITE || !(o->i.dwFlags & MMIO_ALLOCBUF) || !o->i.adwInfo[0]) return MMIOERR_CANNOTEXPAND;
		LONG n = o->i.cchBuffer + (LONG)o->i.adwInfo[0];
		HPSTR p = (HPSTR)GlobalReAlloc(o->i.pchBuffer, (SIZE_T)n, GMEM_MOVEABLE);
		if (!p) return MMIOERR_CANNOTEXPAND;
		o->i.pchNext = p + (o->i.pchNext - o->i.pchBuffer);
		o->i.pchEndRead = p + (o->i.pchEndRead - o->i.pchBuffer);
		o->i.pchBuffer = p;
		o->i.cchBuffer = n;
		o->i.pchEndWrite = p + n;
	} else {
		LONG at = where(o);
		MMRESULT r = flush(o, 0);
		if (r) return r;
		if (o->i.lDiskOffset != at && call(o, MMIOM_SEEK, at, SEEK_SET) == -1) return MMIOERR_CANNOTSEEK;
		empty_at(o, at);
		if (f != MMIO_WRITE) { LRESULT n = call(o, MMIOM_READ, (LPARAM)o->i.pchBuffer, o->i.cchBuffer); if (n < 0) return MMIOERR_CANNOTREAD; o->i.pchEndRead = o->i.pchBuffer + n; }
	}
	if (i) *i = o->i;
	return MMSYSERR_NOERROR;
}
EXPORT LONG WINAPI mmioRead(HMMIO h, HPSTR p, LONG n)
{
	if (bad(h) || n < 0) return -1;
	struct io *o = IO(h);
	LONG got = 0;
	if (!o->i.cchBuffer) { LRESULT r = call(o, MMIOM_READ, (LPARAM)p, n); if (r > 0) o->i.lBufOffset += (LONG)r; return (LONG)r; }
	while (got < n) {
		LONG k = (LONG)min((LONG_PTR)(n - got), o->i.pchEndRead - o->i.pchNext);
		if (k > 0) { memcpy(p + got, o->i.pchNext, (SIZE_T)k); o->i.pchNext += k; got += k; continue; }
		if (o->i.fccIOProc == FOURCC_MEM) break;
		if (mmioAdvance(h, NULL, MMIO_READ)) return got ? got : -1;
		if (o->i.pchEndRead == o->i.pchBuffer) break;
	}
	return got;
}
EXPORT LONG WINAPI mmioWrite(HMMIO h, const char *p, LONG n)
{
	if (bad(h) || n < 0) return -1;
	struct io *o = IO(h);
	LONG put = 0;
	if (!o->i.cchBuffer) { LRESULT r = call(o, MMIOM_WRITE, (LPARAM)p, n); if (r > 0) o->i.lBufOffset += (LONG)r; return (LONG)r; }
	while (put < n) {
		LONG k = (LONG)min((LONG_PTR)(n - put), o->i.pchEndWrite - o->i.pchNext);
		if (k > 0) { memcpy(o->i.pchNext, p + put, (SIZE_T)k); o->i.pchNext += k; put += k; if (o->i.pchNext > o->i.pchEndRead) o->i.pchEndRead = o->i.pchNext; o->i.dwFlags |= MMIO_DIRTY; continue; }
		if (mmioAdvance(h, NULL, MMIO_WRITE)) return put ? put : -1;
	}
	return put;
}
EXPORT LONG WINAPI mmioSeek(HMMIO h, LONG off, int from)
{
	if (bad(h)) return -1;
	struct io *o = IO(h);
	LONG to = off;
	if (from == SEEK_CUR) to += where(o);
	else if (from == SEEK_END) {
		if (o->i.fccIOProc == FOURCC_MEM) to = (LONG)(o->i.pchEndRead - o->i.pchBuffer) + off;
		else { if (flush(o, 0)) return -1; LRESULT e = call(o, MMIOM_SEEK, 0, SEEK_END); if (e < 0) return -1; to = (LONG)e + off; }
	}
	if (to < 0) return -1;
	if (o->i.fccIOProc == FOURCC_MEM) { if (to > o->i.cchBuffer) return -1; o->i.pchNext = o->i.pchBuffer + to; return to; }
	if (o->i.cchBuffer && to >= o->i.lBufOffset && to <= o->i.lBufOffset + (LONG)(o->i.pchEndRead - o->i.pchBuffer)) { o->i.pchNext = o->i.pchBuffer + (to - o->i.lBufOffset); return to; }
	if (flush(o, 0) || call(o, MMIOM_SEEK, to, SEEK_SET) == -1) return -1;
	empty_at(o, to);
	return to;
}

/* ---- chunks ------------------------------------------------------------------------------------------------------------------------- */

EXPORT MMRESULT WINAPI mmioDescend(HMMIO h, LPMMCKINFO c, const MMCKINFO *up, UINT f)
{
	if (bad(h)) return MMSYSERR_INVALHANDLE;
	if (!c) return MMSYSERR_INVALPARAM;
	FOURCC id = c->ckid, type = c->fccType;
	if (f & MMIO_FINDRIFF) { id = FOURCC_RIFF; } else if (f & MMIO_FINDLIST) id = FOURCC_LIST;
	LONG end = up ? (LONG)(up->dwDataOffset + up->cksize) : 0x7fffffff, at = where(IO(h));
	/* a parent whose size is not known yet (being written) has no end */
	if (up && !up->cksize) end = 0x7fffffff;
	if (up && up->dwDataOffset > (DWORD)at) at = mmioSeek(h, (LONG)up->dwDataOffset + (up->ckid == FOURCC_RIFF || up->ckid == FOURCC_LIST ? 4 : 0), SEEK_SET);
	for (;;) {
		DWORD head[3];
		if (at >= end || mmioRead(h, (HPSTR)head, 8) != 8) return MMIOERR_CHUNKNOTFOUND;
		BOOL list = head[0] == FOURCC_RIFF || head[0] == FOURCC_LIST;
		head[2] = 0;
		if (list && mmioRead(h, (HPSTR)&head[2], 4) != 4) return MMIOERR_CHUNKNOTFOUND;
		if (!(f & (MMIO_FINDCHUNK | MMIO_FINDRIFF | MMIO_FINDLIST)) || (head[0] == id && (!(f & (MMIO_FINDRIFF | MMIO_FINDLIST)) || !type || head[2] == type))) {
			c->ckid = head[0];
			c->cksize = head[1];
			c->fccType = head[2];
			c->dwDataOffset = (DWORD)at + 8;
			c->dwFlags = 0;
			return MMSYSERR_NOERROR;
		}
		/* sizes are even in the file */
		LONG64 next = (LONG64)at + 8 + head[1] + (head[1] & 1);
		if (next > 0x7fffffff) return MMIOERR_CHUNKNOTFOUND;
		at = mmioSeek(h, (LONG)next, SEEK_SET);
		if (at < 0) return MMIOERR_CANNOTSEEK;
	}
}
EXPORT MMRESULT WINAPI mmioAscend(HMMIO h, LPMMCKINFO c, UINT f)
{
	UNUSED(f);
	if (bad(h)) return MMSYSERR_INVALHANDLE;
	if (!c) return MMSYSERR_INVALPARAM;
	if (c->dwFlags & MMIO_DIRTY) {
		LONG at = where(IO(h));
		DWORD n = (DWORD)at - c->dwDataOffset;
		if (n & 1) { if (mmioWrite(h, "", 1) != 1) return MMIOERR_CANNOTWRITE; at++; }
		if (n != c->cksize) {
			if (mmioSeek(h, (LONG)c->dwDataOffset - 4, SEEK_SET) < 0) return MMIOERR_CANNOTSEEK;
			if (mmioWrite(h, (const char *)&n, 4) != 4) return MMIOERR_CANNOTWRITE;
			c->cksize = n;
		}
		c->dwFlags &= ~(DWORD)MMIO_DIRTY;
		return mmioSeek(h, at, SEEK_SET) < 0 ? MMIOERR_CANNOTSEEK : MMSYSERR_NOERROR;
	}
	return mmioSeek(h, (LONG)(c->dwDataOffset + c->cksize + (c->cksize & 1)), SEEK_SET) < 0 ? MMIOERR_CANNOTSEEK : MMSYSERR_NOERROR;
}
EXPORT MMRESULT WINAPI mmioCreateChunk(HMMIO h, LPMMCKINFO c, UINT f)
{
	if (bad(h)) return MMSYSERR_INVALHANDLE;
	if (!c) return MMSYSERR_INVALPARAM;
	if (f & MMIO_CREATERIFF) c->ckid = FOURCC_RIFF; else if (f & MMIO_CREATELIST) c->ckid = FOURCC_LIST;
	LONG n = c->ckid == FOURCC_RIFF || c->ckid == FOURCC_LIST ? 12 : 8;
	DWORD head[3] = { c->ckid, c->cksize, c->fccType };
	c->dwDataOffset = (DWORD)where(IO(h)) + 8;
	c->dwFlags = MMIO_DIRTY;
	return mmioWrite(h, (const char *)head, n) == n ? MMSYSERR_NOERROR : MMIOERR_CANNOTWRITE;
}
