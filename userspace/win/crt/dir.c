/* SPDX-License-Identifier: EUPL-1.2 */
/* dir.c: names of files: stat, searching, directories, taking paths apart */
#include "crt.h"

#define S_DIR 0x4000
#define S_CHR 0x2000
#define S_FIFO 0x1000
#define S_REG 0x8000
#define MAX_PATH_ 260

static int lost(void) { dos_error(GetLastError()); return -1; }

/* ---- stat: one full answer, then the four layouts ----------------------------------------------------- */

struct info { unsigned dev; int mode, links; LONG64 size; time64 at, mt, ct; };

static BOOL runs(const WCHAR *name)
{
	static const WCHAR ends[4][5] = { L".exe", L".cmd", L".bat", L".com" };
	const WCHAR *dot = NULL;
	for (; name && *name; name++) dot = *name == '.' ? name : *name == '\\' || *name == '/' ? NULL : dot;
	if (dot) for (int i = 0; i < 4; i++) if (!_wcsicmp(dot, ends[i])) return TRUE;
	return FALSE;
}

static void fill(struct info *o, HANDLE h, const WCHAR *name)
{
	BY_HANDLE_FILE_INFORMATION b;
	*o = (struct info){ .links = 1 };
	if (!GetFileInformationByHandle(h, &b)) memset(&b, 0, sizeof b);
	else if (b.nNumberOfLinks) o->links = b.nNumberOfLinks > SHRT_MAX ? SHRT_MAX : (int)b.nNumberOfLinks;
	BOOL dir = b.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
	int m = 0400 | (b.dwFileAttributes & FILE_ATTRIBUTE_READONLY ? 0 : 0200) | (dir || runs(name) ? 0100 : 0);
	o->mode = (dir ? S_DIR : S_REG) | m | m >> 3 | m >> 6;
	o->size = dir ? 0 : (LONG64)b.nFileSizeHigh << 32 | b.nFileSizeLow;
	o->mt = time_of(&b.ftLastWriteTime);
	o->at = time_of(&b.ftLastAccessTime);
	o->ct = time_of(&b.ftCreationTime);
	if (!o->at) o->at = o->mt;
	if (!o->ct) o->ct = o->mt;
}

static int info_name(struct info *o, const WCHAR *name)
{
	NEED(name, -1);
	if (wcschr(name, '*') || wcschr(name, '?')) { ptd()->doserr = ERROR_FILE_NOT_FOUND; return fail(ENOENT); }
	HANDLE h = CreateFileW(name, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
	if (h == INVALID_HANDLE_VALUE) return lost();
	DWORD type = GetFileType(h);
	if (type == FILE_TYPE_DISK) {
		WCHAR full[4];
		fill(o, h, name);
		if (name[0] && name[1] == ':') o->dev = (name[0] | 32) - 'a';
		else if (GetFullPathNameW(name, 0, NULL, NULL) && GetCurrentDirectoryW(0, NULL)) {
			WCHAR cwd[MAX_PATH_];
			DWORD n = GetCurrentDirectoryW(COUNT(cwd), cwd);
			full[0] = n && n < COUNT(cwd) ? cwd[0] : 'C';
			o->dev = (full[0] | 32) - 'a';
		}
	} else *o = (struct info){ .mode = (type == FILE_TYPE_CHAR ? S_CHR : S_FIFO) | 0666, .links = 1 };
	CloseHandle(h);
	return 0;
}

static int info_fd(struct info *o, int fd)
{
	struct fd *f = fd_get(fd);
	if (!f) return -1;
	DWORD type = GetFileType(f->h), n = 0;
	if (type == FILE_TYPE_DISK) { fill(o, f->h, NULL); o->dev = 0; }
	else {
		*o = (struct info){ .dev = fd, .mode = type == FILE_TYPE_CHAR ? S_CHR : S_FIFO, .links = 1 };
		if (type == FILE_TYPE_PIPE && PeekNamedPipe(f->h, NULL, 0, NULL, &n, NULL)) o->size = n;
	}
	fd_put(f);
	return 0;
}

#define STAT(tag, size_type, time_type) \
	struct stat_##tag { unsigned dev; USHORT ino, mode; short links, uid, gid; unsigned rdev; size_type size; time_type at, mt, ct; }; \
	static int give_##tag(struct stat_##tag *s, const struct info *i, int r) \
	{ \
		if (r) return r; \
		if ((size_type)i->size != i->size) return fail(EOVERFLOW); \
		*s = (struct stat_##tag){ i->dev, 0, (USHORT)i->mode, (short)i->links, 0, 0, i->dev, (size_type)i->size, (time_type)i->at, (time_type)i->mt, (time_type)i->ct }; \
		return 0; \
	} \
	EXPORT int __cdecl _wstat##tag(const WCHAR *n, struct stat_##tag *s) { struct info i; NEED(s, -1); return give_##tag(s, &i, info_name(&i, n)); } \
	EXPORT int __cdecl _stat##tag(const char *n, struct stat_##tag *s) { NEED(n && s, -1); WTMP(w, n); return _wstat##tag(w.s, s); } \
	EXPORT int __cdecl _fstat##tag(int fd, struct stat_##tag *s) { struct info i; NEED(s, -1); return give_##tag(s, &i, info_fd(&i, fd)); }
STAT(32, LONG, LONG)
STAT(32i64, LONG64, LONG)
STAT(64i32, LONG, LONG64)
STAT(64, LONG64, LONG64)
_Static_assert(sizeof(struct stat_32) == 36 && sizeof(struct stat_32i64) == 48 && sizeof(struct stat_64i32) == 48 && sizeof(struct stat_64) == 56, "stat");

/* ---- _findfirst ------------------------------------------------------------------------------------------- */

static time64 file_time_or(const FILETIME *f) { return f->dwLowDateTime | f->dwHighDateTime ? time_of(f) : -1; }

#define FIND(tag, size_type, time_type) \
	struct find_##tag { unsigned attr; time_type ct, at, mt; size_type size; char name[MAX_PATH_]; }; \
	struct wfind_##tag { unsigned attr; time_type ct, at, mt; size_type size; WCHAR name[MAX_PATH_]; }; \
	static void found_##tag(struct wfind_##tag *o, const WIN32_FIND_DATAW *f) \
	{ \
		o->attr = f->dwFileAttributes == FILE_ATTRIBUTE_NORMAL ? 0 : f->dwFileAttributes; \
		o->ct = (time_type)file_time_or(&f->ftCreationTime); \
		o->at = (time_type)file_time_or(&f->ftLastAccessTime); \
		o->mt = (time_type)file_time_or(&f->ftLastWriteTime); \
		o->size = (size_type)((ULONG64)f->nFileSizeHigh << 32 | f->nFileSizeLow); \
		wcscpy(o->name, f->cFileName); \
	} \
	static int narrowed_##tag(struct find_##tag *o, const struct wfind_##tag *w) \
	{ \
		memcpy(o, w, offsetof(struct find_##tag, name)); \
		int e = narrow_to(o->name, sizeof o->name, w->name); \
		return e ? fail(e) : 0; \
	} \
	EXPORT intptr_t __cdecl _wfindfirst##tag(const WCHAR *n, struct wfind_##tag *o) \
	{ \
		WIN32_FIND_DATAW f; \
		NEED(n && o, -1); \
		HANDLE h = FindFirstFileW(n, &f); \
		if (h == INVALID_HANDLE_VALUE) return lost(); \
		found_##tag(o, &f); \
		return (intptr_t)h; \
	} \
	EXPORT int __cdecl _wfindnext##tag(intptr_t h, struct wfind_##tag *o) \
	{ \
		WIN32_FIND_DATAW f; \
		NEED(h != -1 && o, -1); \
		if (!FindNextFileW((HANDLE)h, &f)) return lost(); \
		found_##tag(o, &f); \
		return 0; \
	} \
	EXPORT intptr_t __cdecl _findfirst##tag(const char *n, struct find_##tag *o) \
	{ \
		struct wfind_##tag t; \
		NEED(n && o, -1); \
		WTMP(w, n); \
		intptr_t h = _wfindfirst##tag(w.s, &t); \
		if (h != -1 && narrowed_##tag(o, &t)) { FindClose((HANDLE)h); return -1; } \
		return h; \
	} \
	EXPORT int __cdecl _findnext##tag(intptr_t h, struct find_##tag *o) \
	{ \
		struct wfind_##tag t; \
		NEED(o, -1); \
		int r = _wfindnext##tag(h, &t); \
		return r ? r : narrowed_##tag(o, &t); \
	}
FIND(32, ULONG, LONG)
FIND(32i64, LONG64, LONG)
FIND(64i32, ULONG, LONG64)
FIND(64, LONG64, LONG64)
EXPORT int __cdecl _findclose(intptr_t h) { if (FindClose((HANDLE)h)) return 0; return fail(EINVAL); }

/* ---- files as a whole ------------------------------------------------------------------------------------------ */

EXPORT int __cdecl _waccess_s(const WCHAR *n, int mode)
{
	NEED(n && !(mode & ~6), EINVAL);
	DWORD a = GetFileAttributesW(n);
	if (a == INVALID_FILE_ATTRIBUTES) { lost(); return errno; }
	if (mode & 2 && a & FILE_ATTRIBUTE_READONLY && !(a & FILE_ATTRIBUTE_DIRECTORY)) { ptd()->doserr = ERROR_ACCESS_DENIED; return errno = EACCES; }
	return 0;
}
EXPORT int __cdecl _waccess(const WCHAR *n, int mode) { return _waccess_s(n, mode) ? -1 : 0; }
EXPORT int __cdecl _access_s(const char *n, int mode) { NEED(n, EINVAL); WTMP(w, n); return _waccess_s(w.s, mode); }
EXPORT int __cdecl _access(const char *n, int mode) { return _access_s(n, mode) ? -1 : 0; }
EXPORT int __cdecl _wchmod(const WCHAR *n, int mode)
{
	NEED(n, -1);
	DWORD a = GetFileAttributesW(n);
	if (a == INVALID_FILE_ATTRIBUTES) return lost();
	a = mode & 0200 ? a & ~FILE_ATTRIBUTE_READONLY : a | FILE_ATTRIBUTE_READONLY;
	return SetFileAttributesW(n, a) ? 0 : lost();
}
EXPORT int __cdecl _chmod(const char *n, int mode) { NEED(n, -1); WTMP(w, n); return _wchmod(w.s, mode); }
EXPORT int __cdecl _wrename(const WCHAR *a, const WCHAR *b) { NEED(a && b, -1); return MoveFileExW(a, b, MOVEFILE_COPY_ALLOWED) ? 0 : lost(); }
EXPORT int __cdecl rename(const char *a, const char *b) { NEED(a && b, -1); WTMP(x, a); WTMP(y, b); return _wrename(x.s, y.s); }
EXPORT int __cdecl _wremove(const WCHAR *n) { NEED(n, -1); return DeleteFileW(n) ? 0 : lost(); }
EXPORT int __cdecl _wunlink(const WCHAR *n) { return _wremove(n); }
EXPORT int __cdecl remove(const char *n) { NEED(n, -1); WTMP(w, n); return _wremove(w.s); }
EXPORT int __cdecl _unlink(const char *n) { return remove(n); }
EXPORT int __cdecl _wmkdir(const WCHAR *n) { NEED(n, -1); return CreateDirectoryW(n, NULL) ? 0 : lost(); }
EXPORT int __cdecl _mkdir(const char *n) { NEED(n, -1); WTMP(w, n); return _wmkdir(w.s); }
EXPORT int __cdecl _wrmdir(const WCHAR *n) { NEED(n, -1); return RemoveDirectoryW(n) ? 0 : lost(); }
EXPORT int __cdecl _rmdir(const char *n) { NEED(n, -1); WTMP(w, n); return _wrmdir(w.s); }
EXPORT int __cdecl _wchdir(const WCHAR *n) { NEED(n, -1); return SetCurrentDirectoryW(n) ? 0 : lost(); }
EXPORT int __cdecl _chdir(const char *n) { NEED(n, -1); WTMP(w, n); return _wchdir(w.s); }

/* ---- drives and the current directory ------------------------------------------------------------------------------- */

EXPORT ULONG __cdecl _getdrives(void) { return GetLogicalDrives(); }
EXPORT int __cdecl _getdrive(void)
{
	WCHAR b[MAX_PATH_ + 1];
	DWORD n = GetCurrentDirectoryW(COUNT(b), b);
	return n && n < COUNT(b) && b[1] == ':' ? (b[0] | 32) - 'a' + 1 : 0;
}
EXPORT int __cdecl _chdrive(int d)
{
	WCHAR n[3] = { (WCHAR)('A' + d - 1), ':', 0 };
	NEED(d >= 1 && d <= 26, -1);
	if (SetCurrentDirectoryW(n)) return 0;
	lost();
	errno = EACCES;
	return -1;
}
struct free_space { unsigned clusters, avail, per_cluster, sector; };
EXPORT unsigned __cdecl _getdiskfree(unsigned d, struct free_space *f)
{
	WCHAR n[4] = { (WCHAR)('A' + d - 1), ':', '\\', 0 };
	NEED(f && d <= 26, ERROR_INVALID_PARAMETER);
	return GetDiskFreeSpaceW(d ? n : NULL, (DWORD *)&f->per_cluster, (DWORD *)&f->sector, (DWORD *)&f->avail, (DWORD *)&f->clusters) ? 0 : GetLastError();
}

static WCHAR *cwd_of(int drive)         /* malloc'd */
{
	WCHAR n[4] = { (WCHAR)('A' + drive - 1), ':', '.', 0 };
	DWORD len = drive ? GetFullPathNameW(n, 0, NULL, NULL) : GetCurrentDirectoryW(0, NULL);
	if (drive && !(GetLogicalDrives() >> (drive - 1) & 1)) { ptd()->doserr = ERROR_INVALID_DRIVE; errno = EACCES; bad_param(); return NULL; }
	WCHAR *b = len ? malloc((len + 1) * 2) : NULL;
	if (!b) { errno = ENOMEM; return NULL; }
	len = drive ? GetFullPathNameW(n, len + 1, b, NULL) : GetCurrentDirectoryW(len + 1, b);
	if (!len) { free(b); lost(); return NULL; }
	return b;
}
EXPORT WCHAR *__cdecl _wgetdcwd(int drive, WCHAR *b, int max)
{
	NEED(max >= 0 && (!b || max > 0), NULL);
	WCHAR *s = cwd_of(drive);
	if (!s) return NULL;
	SIZE_T n = wcslen(s) + 1;
	if (!b) { WCHAR *r = n < (SIZE_T)max ? realloc(s, max * 2) : NULL; return r ? r : s; }
	if (n > (SIZE_T)max) { free(s); errno = ERANGE; return NULL; }
	memcpy(b, s, n * 2);
	free(s);
	return b;
}
EXPORT char *__cdecl _getdcwd(int drive, char *b, int max)
{
	NEED(max >= 0 && (!b || max > 0), NULL);
	WCHAR *w = cwd_of(drive);
	char *s = w ? narrow(w) : NULL;
	free(w);
	if (!s) return NULL;
	SIZE_T n = strlen(s) + 1;
	if (!b) { char *r = n < (SIZE_T)max ? realloc(s, max) : NULL; return r ? r : s; }
	if (n > (SIZE_T)max) { free(s); errno = ERANGE; return NULL; }
	memcpy(b, s, n);
	free(s);
	return b;
}
EXPORT WCHAR *__cdecl _wgetcwd(WCHAR *b, int n) { return _wgetdcwd(0, b, n); }
EXPORT char *__cdecl _getcwd(char *b, int n) { return _getdcwd(0, b, n); }

EXPORT WCHAR *__cdecl _wfullpath(WCHAR *b, const WCHAR *n, SIZE_T max)
{
	if (!n || !*n) return _wgetcwd(b, max > INT_MAX ? INT_MAX : (int)max);
	DWORD len = GetFullPathNameW(n, 0, NULL, NULL);
	if (!len) { lost(); return NULL; }
	if (b) {
		NEED(max, NULL);
		*b = 0;
		if (len > max) { errno = ERANGE; return NULL; }
	} else if (!(b = malloc(len * 2))) return NULL;
	GetFullPathNameW(n, len, b, NULL);
	return b;
}
EXPORT char *__cdecl _fullpath(char *b, const char *n, SIZE_T max)
{
	if (!n || !*n) return _getcwd(b, max > INT_MAX ? INT_MAX : (int)max);
	WTMP(w, n);
	WCHAR *full = _wfullpath(NULL, w.s, 0);
	char *s = full ? narrow(full) : NULL;
	free(full);
	if (!b || !s) return s;
	SIZE_T len = strlen(s) + 1;
	if (max < len) errno = ERANGE;
	else memcpy(b, s, len);
	free(s);
	return max < len ? NULL : b;
}

/* ---- taking apart and putting together --------------------------------------------------------------------------------- */

/* one part into its buffer; TRUE when it does not fit */
INLINE BOOL part(void *to, SIZE_T max, const void *from, SIZE_T n, BOOL checked, SIZE_T legacy, BOOL w)
{
	if (!to) return FALSE;
	if (!checked) { if (n >= legacy) n = legacy - 1; }
	else if (n >= max) return TRUE;
	memcpy(to, from, n << w);
	chr_set(to, n, 0, w);
	return FALSE;
}
INLINE int split(const void *s, void *d, SIZE_T nd, void *dir, SIZE_T ndir, void *f, SIZE_T nf, void *e, SIZE_T ne, BOOL checked, BOOL w)
{
	SIZE_T i = 0, slash = 0, dot = 0, len;
	NEED(!checked || (s && !d == !nd && !dir == !ndir && !f == !nf && !e == !ne), EINVAL);
	if (!s) return errno = EINVAL;
	if (chr_at(s, 0, w) && chr_at(s, 1, w) == ':') i = 2;
	BOOL bad = part(d, nd, s, i, checked, 3, w);
	slash = i;
	for (len = i; chr_at(s, len, w); len++) {
		unsigned c = chr_at(s, len, w);
		if (c == '\\' || c == '/') { slash = len + 1; dot = 0; }
		else if (c == '.') dot = len;
	}
	if (!dot) dot = len;
	bad |= part(dir, ndir, chr_ptr(s, i, w), slash - i, checked, 256, w);
	bad |= part(f, nf, chr_ptr(s, slash, w), dot - slash, checked, 256, w);
	bad |= part(e, ne, chr_ptr(s, dot, w), len - dot, checked, 256, w);
	if (!bad) return 0;
	if (d) chr_set(d, 0, 0, w);
	if (dir) chr_set(dir, 0, 0, w);
	if (f) chr_set(f, 0, 0, w);
	if (e) chr_set(e, 0, 0, w);
	return errno = ERANGE;
}
EXPORT void __cdecl _splitpath(const char *s, char *d, char *dir, char *f, char *e) { split(s, d, 0, dir, 0, f, 0, e, 0, FALSE, FALSE); }
EXPORT void __cdecl _wsplitpath(const WCHAR *s, WCHAR *d, WCHAR *dir, WCHAR *f, WCHAR *e) { split(s, d, 0, dir, 0, f, 0, e, 0, FALSE, TRUE); }
EXPORT int __cdecl _splitpath_s(const char *s, char *d, SIZE_T nd, char *dir, SIZE_T ndir, char *f, SIZE_T nf, char *e, SIZE_T ne) { return split(s, d, nd, dir, ndir, f, nf, e, ne, TRUE, FALSE); }
EXPORT int __cdecl _wsplitpath_s(const WCHAR *s, WCHAR *d, SIZE_T nd, WCHAR *dir, SIZE_T ndir, WCHAR *f, SIZE_T nf, WCHAR *e, SIZE_T ne) { return split(s, d, nd, dir, ndir, f, nf, e, ne, TRUE, TRUE); }

INLINE int join(void *b, SIZE_T max, const void *d, const void *dir, const void *f, const void *e, BOOL w)
{
	SIZE_T n = 0;
	NEED(b && max, EINVAL);
	#define ADD(c) do { if (n + 1 >= max) { chr_set(b, 0, 0, w); return errno = ERANGE; } chr_set(b, n++, c, w); } while (0)
	if (d && chr_at(d, 0, w)) { ADD(chr_at(d, 0, w)); ADD(':'); }
	if (dir && chr_at(dir, 0, w)) {
		unsigned c = 0;
		for (SIZE_T i = 0; chr_at(dir, i, w); i++) { c = chr_at(dir, i, w); ADD(c); }
		if (c != '\\' && c != '/') ADD('\\');
	}
	for (SIZE_T i = 0; f && chr_at(f, i, w); i++) ADD(chr_at(f, i, w));
	if (e && chr_at(e, 0, w)) {
		if (chr_at(e, 0, w) != '.') ADD('.');
		for (SIZE_T i = 0; chr_at(e, i, w); i++) ADD(chr_at(e, i, w));
	}
	#undef ADD
	chr_set(b, n, 0, w);
	return 0;
}
EXPORT int __cdecl _makepath_s(char *b, SIZE_T n, const char *d, const char *dir, const char *f, const char *e) { return join(b, n, d, dir, f, e, FALSE); }
EXPORT int __cdecl _wmakepath_s(WCHAR *b, SIZE_T n, const WCHAR *d, const WCHAR *dir, const WCHAR *f, const WCHAR *e) { return join(b, n, d, dir, f, e, TRUE); }
EXPORT void __cdecl _makepath(char *b, const char *d, const char *dir, const char *f, const char *e) { join(b, MAX_PATH_, d, dir, f, e, FALSE); }
EXPORT void __cdecl _wmakepath(WCHAR *b, const WCHAR *d, const WCHAR *dir, const WCHAR *f, const WCHAR *e) { join(b, MAX_PATH_, d, dir, f, e, TRUE); }

/* a file in the current directory or in one of the directories of an environment variable */
EXPORT int __cdecl _wsearchenv_s(const WCHAR *f, const WCHAR *var, WCHAR *b, SIZE_T max)
{
	NEED(f && var && b && max, EINVAL);
	*b = 0;
	if (!*f) return errno = ENOENT;
	if (GetFileAttributesW(f) != INVALID_FILE_ATTRIBUTES) {
		WCHAR *full = _wfullpath(NULL, f, 0);
		SIZE_T n = full ? wcslen(full) + 1 : 0;
		if (n && n <= max) memcpy(b, full, n * 2);
		free(full);
		return n && n <= max ? 0 : (errno = ERANGE);
	}
	const WCHAR *list = _wgetenv(var);
	SIZE_T nf = wcslen(f);
	while (list && *list) {
		const WCHAR *end = wcschr(list, ';');
		SIZE_T n = end ? (SIZE_T)(end - list) : wcslen(list);
		if (n >= 2 && list[0] == '"' && list[n - 1] == '"') { list++; n -= 2; }
		if (n) {
			WCHAR *t = malloc((n + nf + 2) * 2);
			if (!t) return errno = ENOMEM;
			memcpy(t, list, n * 2);
			if (t[n - 1] != '\\' && t[n - 1] != '/' && t[n - 1] != ':') t[n++] = '\\';
			memcpy(t + n, f, (nf + 1) * 2);
			if (GetFileAttributesW(t) != INVALID_FILE_ATTRIBUTES) {
				BOOL fits = n + nf < max;
				if (fits) memcpy(b, t, (n + nf + 1) * 2);
				free(t);
				return fits ? 0 : (errno = ERANGE);
			}
			free(t);
		}
		list = end ? end + 1 : NULL;
	}
	return errno = ENOENT;
}
EXPORT int __cdecl _searchenv_s(const char *f, const char *var, char *b, SIZE_T max)
{
	NEED(f && var && b && max, EINVAL);
	*b = 0;
	WTMP(wf, f);
	WTMP(wv, var);
	WCHAR *t = malloc(32768 * 2);
	if (!t) return errno = ENOMEM;
	int e = _wsearchenv_s(wf.s, wv.s, t, 32768);
	if (!e && (e = narrow_to(b, max, t))) errno = e;
	free(t);
	return e;
}
EXPORT void __cdecl _searchenv(const char *f, const char *var, char *b) { _searchenv_s(f, var, b, MAX_PATH_); }
EXPORT void __cdecl _wsearchenv(const WCHAR *f, const WCHAR *var, WCHAR *b) { _wsearchenv_s(f, var, b, MAX_PATH_); }

/* "fileXXXXXX": a letter and the number of the thread, as documented; a random try after the 26 letters */
INLINE int temp_name(void *s, SIZE_T max, BOOL w)
{
	NEED(s && max, EINVAL);
	SIZE_T n = 0;
	while (n < max && chr_at(s, n, w)) n++;
	NEED(n < max && n >= 6, EINVAL);
	for (SIZE_T i = n - 6; i < n; i++) NEED(chr_at(s, i, w) == 'X', EINVAL);
	ULONG id = GetCurrentThreadId() % 100000;
	for (int turn = 0; turn < 26; turn++) {
		ULONG v = id;
		chr_set(s, n - 6, 'a' + turn, w);
		for (SIZE_T i = n - 1; i >= n - 5; i--, v /= 10) chr_set(s, i, '0' + v % 10, w);
		int e = w ? _waccess_s(s, 0) : _access_s(s, 0);
		if (e == ENOENT) { errno = 0; return 0; }
	}
	chr_set(s, 0, 0, w);
	return errno = EEXIST;
}
EXPORT int __cdecl _mktemp_s(char *s, SIZE_T n) { return temp_name(s, n, FALSE); }
EXPORT int __cdecl _wmktemp_s(WCHAR *s, SIZE_T n) { return temp_name(s, n, TRUE); }
EXPORT char *__cdecl _mktemp(char *s) { NEED(s, NULL); return temp_name(s, strlen(s) + 1, FALSE) ? NULL : s; }
EXPORT WCHAR *__cdecl _wmktemp(WCHAR *s) { NEED(s, NULL); return temp_name(s, wcslen(s) + 1, TRUE) ? NULL : s; }
