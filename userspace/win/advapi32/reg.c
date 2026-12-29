/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * reg.c: the registry. A key is a directory below C:\windows\registry, a value
 * is a file in it: "=NAME", the type in 4 bytes, then the data. No server and
 * no lock are needed: a value is written beside its place and renamed, so a
 * reader sees the old one or the new one. Names keep their letters and are
 * found without regard to case.
 */
#include "adv.h"

#define MAGIC 0x59454b52u
#define PATHMAX 4096
struct key { DWORD magic; ULONG root; char path[]; };

struct lxstat { ULONG64 dev, ino, nlink; ULONG mode, uid, gid, pad; ULONG64 rdev; LONG64 size, blksize, blocks, at, atn, mt, mtn, ct, ctn, x[3]; };

/* ---- names of files ------------------------------------------------------------------------------ */

static BOOL plain(BYTE c, BOOL first) { return c >= 32 && c != '/' && c != '%' && !(first && (c == '.' || c == '=')); }

static int encode(const WCHAR *w, int n, char *out, int max)
{
	char u[1024];
	int k = n ? WideCharToMultiByte(CP_UTF8, 0, w, n, u, sizeof u, NULL, NULL) : 0, o = 0;
	if (n && !k) return -1;
	for (int i = 0; i < k; i++) {
		if (o + 4 > max) return -1;
		if (plain(u[i], !i)) out[o++] = u[i]; else o += _snprintf(out + o, 4, "%%%02X", (BYTE)u[i]);
	}
	out[o] = 0;
	return o > 250 ? -1 : o;
}
static int hexval(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : 0; }
static int decode(const char *s, WCHAR *out, int max)
{
	char u[256];
	int k = 0;
	for (; *s && k < 255; s++) if (*s == '%' && s[1] && s[2]) { u[k++] = hexval(s[1]) << 4 | hexval(s[2]); s += 2; } else u[k++] = *s;
	int n = k ? MultiByteToWideChar(CP_UTF8, 0, u, k, out, max - 1) : 0;
	out[n] = 0;
	return n;
}

/* ---- directories --------------------------------------------------------------------------------- */

struct list { int fd; LONG n, at; BYTE b[8192]; };
static BOOL list_open(struct list *l, const char *path) { l->n = l->at = 0; l->fd = (int)lx(LX_open, path, 0x90000 /* O_DIRECTORY | O_CLOEXEC */, 0); return l->fd >= 0; }
static void list_close(struct list *l) { lx(LX_close, l->fd); }
/* subkeys (value = FALSE) or values, without "=" */
static const char *list_next(struct list *l, BOOL value)
{
	for (;;) {
		if (l->at >= l->n) { l->n = (LONG)lx(LX_getdents64, l->fd, l->b, sizeof l->b); l->at = 0; if (l->n <= 0) return NULL; }
		BYTE *e = l->b + l->at;
		const char *name = (char *)e + 19;
		l->at += *(USHORT *)(e + 16);
		if (*name == '.' || (*name == '=') != value) continue;
		return name + value;
	}
}

/* name (encoded) in dir as it is really written; FALSE = not there */
static BOOL find(const char *dir, char *name, BOOL value)
{
	char p[PATHMAX];
	struct list *l;
	const char *e;
	WCHAR a[256], b[256];
	BOOL hit = FALSE;
	_snprintf(p, sizeof p, "%s/%s%s", dir, value ? "=" : "", name);
	if (!lx(LX_access, p, 0)) return TRUE;
	if (!(l = HeapAlloc(GetProcessHeap(), 0, sizeof *l))) return FALSE;
	if (list_open(l, dir)) {
		int n = decode(name, a, 256);
		while (!hit && (e = list_next(l, value)))
			if (CompareStringOrdinal(a, n, b, decode(e, b, 256), TRUE) == CSTR_EQUAL) { memcpy(name, e, strlen(e) + 1); hit = TRUE; }
		list_close(l);
	}
	release(l);
	return hit;
}

static void make_dirs(char *p)
{
	for (char *s = p + 1; ; s++) {
		if (*s && *s != '/') continue;
		char c = *s;
		*s = 0;
		lx(LX_mkdir, p, 0700);
		*s = c;
		if (!c) return;
	}
}

static const char *base(void)
{
	static char b[1200];
	static LONG ready;
	if (!ready) {
		char t[1100];
		RtxDosToUnix(L"C:\\", t, sizeof t);
		SIZE_T n = strlen(t);
		if (n > 1 && t[n - 1] == '/') t[n - 1] = 0;
		_snprintf(b, sizeof b, "%s/windows/registry", t);
		InterlockedExchange(&ready, 1);
	}
	return b;
}

/* HKEY_CLASSES_ROOT and the like: numbers, extended with their sign or not */
static BOOL predefined(HKEY h)
{
	LONG_PTR v = (LONG_PTR)h;
	return (ULONG)v >> 4 == 0x8000000 && (v == (LONG)v || (ULONG_PTR)v == (ULONG)v);
}

static void seed(void);
static LSTATUS where(HKEY h, char *p)
{
	const struct key *k = (void *)h;
	const char *r;
	switch ((ULONG)(ULONG_PTR)h) {
	case 0x80000000: r = "HKLM/Software/Classes"; break;
	case 0x80000001: r = "HKCU"; break;
	case 0x80000002: r = "HKLM"; break;
	case 0x80000003: r = "HKU"; break;
	case 0x80000005: r = "HKLM/System/CurrentControlSet/Hardware Profiles/Current"; break;
	default:
		if (!h || ((LONG_PTR)h < 0 && (LONG_PTR)h == (LONG)(LONG_PTR)h) || (ULONG_PTR)h < 0x10000 || (ULONG_PTR)h & 7 || k->magic != MAGIC) return ERROR_INVALID_HANDLE;
		lstrcpyA(p, k->path);
		return lx(LX_access, p, 0) ? ERROR_KEY_DELETED : 0;
	}
	seed();
	_snprintf(p, PATHMAX, "%s/%s", base(), r);
	if (lx(LX_access, p, 0)) make_dirs(p);
	return 0;
}

static LSTATUS lxerror(LONG_PTR r)
{
	switch (-r) {
	case 2: return ERROR_FILE_NOT_FOUND;
	case 1: case 13: case 30: return ERROR_ACCESS_DENIED;
	case 28: return ERROR_DISK_FULL;
	case 12: return ERROR_NOT_ENOUGH_MEMORY;
	case 36: return ERROR_INVALID_PARAMETER;
	default: return ERROR_REGISTRY_IO_FAILED;
	}
}

/* p: directory of h, then of its subkey. make: what is missing is made; *made tells whether the last part was */
static LSTATUS walk(HKEY h, const WCHAR *sub, char *p, BOOL make, BOOL *made)
{
	LSTATUS e = where(h, p);
	if (made) *made = FALSE;
	if (e) return e;
	while (sub && *sub) {
		const WCHAR *end = sub;
		char name[1024];
		SIZE_T n = strlen(p);
		while (*end && *end != '\\') end++;
		if (end == sub) { sub++; continue; }
		if (end - sub > 255 || encode(sub, end - sub, name, sizeof name) < 0) return ERROR_INVALID_PARAMETER;
		BOOL there = find(p, name, FALSE);
		if (!there && !make) return ERROR_FILE_NOT_FOUND;
		if (n + strlen(name) + 2 > PATHMAX - 260) return ERROR_INVALID_PARAMETER;
		_snprintf(p + n, PATHMAX - n, "/%s", name);
		if (!there) { LONG_PTR r = lx(LX_mkdir, p, 0700); if (r < 0 && r != -17) return lxerror(r); }
		if (made) *made = !there;
		sub = *end ? end + 1 : end;
	}
	return 0;
}

static LSTATUS key_new(const char *p, HKEY *out)
{
	struct key *k = alloc(sizeof *k + strlen(p) + 1);
	if (!k) return ERROR_NOT_ENOUGH_MEMORY;
	k->magic = MAGIC;
	lstrcpyA(k->path, p);
	*out = (HKEY)k;
	return 0;
}

/* ---- keys ------------------------------------------------------------------------------------------- */

EXPORT LSTATUS WINAPI RegOpenKeyExW(HKEY h, LPCWSTR sub, DWORD opt, REGSAM sam, PHKEY out)
{
	char p[PATHMAX];
	(void)opt; (void)sam;
	if (!out) return ERROR_INVALID_PARAMETER;
	if ((!sub || !*sub) && predefined(h)) { *out = h; return 0; }
	LSTATUS e = walk(h, sub, p, FALSE, NULL);
	if (e) { *out = NULL; return e; }
	return key_new(p, out);
}
EXPORT LSTATUS WINAPI RegCreateKeyExW(HKEY h, LPCWSTR sub, DWORD z, LPWSTR cls, DWORD opt, REGSAM sam, CONST LPSECURITY_ATTRIBUTES sa, PHKEY out, LPDWORD disp)
{
	char p[PATHMAX];
	BOOL made;
	(void)z; (void)cls; (void)opt; (void)sam; (void)sa;
	if (!out) return ERROR_INVALID_PARAMETER;
	LSTATUS e = walk(h, sub, p, TRUE, &made);
	if (e) return e;
	if (disp) *disp = made ? REG_CREATED_NEW_KEY : REG_OPENED_EXISTING_KEY;
	return key_new(p, out);
}
#define VIA(call) WCHAR *w = wide(sub); LSTATUS e = sub && !w ? ERROR_NOT_ENOUGH_MEMORY : call; release(w); return e
EXPORT LSTATUS WINAPI RegOpenKeyExA(HKEY h, LPCSTR sub, DWORD opt, REGSAM sam, PHKEY out) { VIA(RegOpenKeyExW(h, w, opt, sam, out)); }
EXPORT LSTATUS WINAPI RegCreateKeyExA(HKEY h, LPCSTR sub, DWORD z, LPSTR cls, DWORD opt, REGSAM sam, CONST LPSECURITY_ATTRIBUTES sa, PHKEY out, LPDWORD disp) { (void)cls; VIA(RegCreateKeyExW(h, w, z, NULL, opt, sam, sa, out, disp)); }
EXPORT LSTATUS WINAPI RegOpenKeyW(HKEY h, LPCWSTR sub, PHKEY out) { return RegOpenKeyExW(h, sub, 0, MAXIMUM_ALLOWED, out); }
EXPORT LSTATUS WINAPI RegOpenKeyA(HKEY h, LPCSTR sub, PHKEY out) { return RegOpenKeyExA(h, sub, 0, MAXIMUM_ALLOWED, out); }
EXPORT LSTATUS WINAPI RegCreateKeyW(HKEY h, LPCWSTR sub, PHKEY out) { return RegCreateKeyExW(h, sub, 0, NULL, 0, MAXIMUM_ALLOWED, NULL, out, NULL); }
EXPORT LSTATUS WINAPI RegCreateKeyA(HKEY h, LPCSTR sub, PHKEY out) { return RegCreateKeyExA(h, sub, 0, NULL, 0, MAXIMUM_ALLOWED, NULL, out, NULL); }
EXPORT LSTATUS WINAPI RegOpenCurrentUser(REGSAM sam, PHKEY out) { (void)sam; *out = HKEY_CURRENT_USER; return 0; }
EXPORT LSTATUS WINAPI RegCloseKey(HKEY h)
{
	struct key *k = (void *)h;
	if (predefined(h)) return 0;
	if ((ULONG_PTR)h < 0x10000 || (ULONG_PTR)h & 7 || (LONG_PTR)h < 0 || k->magic != MAGIC) return ERROR_INVALID_HANDLE;
	k->magic = 0;
	release(k);
	return 0;
}
EXPORT LSTATUS WINAPI RegFlushKey(HKEY h) { char p[PATHMAX]; return where(h, p); }

static LSTATUS drop_values(const char *p)
{
	struct list *l = alloc(sizeof *l);
	const char *e;
	char f[PATHMAX];
	if (!l) return ERROR_NOT_ENOUGH_MEMORY;
	if (list_open(l, p)) {
		while ((e = list_next(l, TRUE))) { _snprintf(f, sizeof f, "%s/=%s", p, e); lx(LX_unlink, f); }
		list_close(l);
	}
	release(l);
	return 0;
}
static BOOL has_subkeys(const char *p)
{
	struct list *l = alloc(sizeof *l);
	BOOL r = FALSE;
	if (l && list_open(l, p)) { r = list_next(l, FALSE) != NULL; list_close(l); }
	release(l);
	return r;
}
EXPORT LSTATUS WINAPI RegDeleteKeyExW(HKEY h, LPCWSTR sub, REGSAM sam, DWORD z)
{
	char p[PATHMAX];
	(void)sam; (void)z;
	if (!sub) return ERROR_INVALID_PARAMETER;
	LSTATUS e = walk(h, sub, p, FALSE, NULL);
	if (e) return e;
	if (has_subkeys(p)) return ERROR_ACCESS_DENIED;         /* only a key without subkeys goes */
	drop_values(p);
	LONG_PTR r = lx(LX_rmdir, p);
	return r < 0 ? lxerror(r) : 0;
}
EXPORT LSTATUS WINAPI RegDeleteKeyExA(HKEY h, LPCSTR sub, REGSAM sam, DWORD z) { VIA(RegDeleteKeyExW(h, w, sam, z)); }
EXPORT LSTATUS WINAPI RegDeleteKeyW(HKEY h, LPCWSTR sub) { return RegDeleteKeyExW(h, sub, 0, 0); }
EXPORT LSTATUS WINAPI RegDeleteKeyA(HKEY h, LPCSTR sub) { return RegDeleteKeyExA(h, sub, 0, 0); }

static LSTATUS drop_tree(char *p, BOOL self)
{
	struct list *l;
	SIZE_T n = strlen(p);
	LSTATUS e = 0;
	for (;;) {
		char name[256];
		const char *s = NULL;
		if (!(l = alloc(sizeof *l))) return ERROR_NOT_ENOUGH_MEMORY;
		if (list_open(l, p)) { s = list_next(l, FALSE); if (s) lstrcpynA(name, s, 256); list_close(l); }
		release(l);
		if (!s) break;
		_snprintf(p + n, PATHMAX - n, "/%s", name);
		e = drop_tree(p, TRUE);
		p[n] = 0;
		if (e) return e;
	}
	drop_values(p);
	if (self) { LONG_PTR r = lx(LX_rmdir, p); if (r < 0) return lxerror(r); }
	return 0;
}
EXPORT LSTATUS WINAPI RegDeleteTreeW(HKEY h, LPCWSTR sub) { char p[PATHMAX]; LSTATUS e = walk(h, sub, p, FALSE, NULL); return e ? e : drop_tree(p, sub && *sub); }
EXPORT LSTATUS WINAPI RegDeleteTreeA(HKEY h, LPCSTR sub) { VIA(RegDeleteTreeW(h, w)); }

/* ---- values -------------------------------------------------------------------------------------------- */

/* the file of a value in p; there = whether it exists */
static LSTATUS value_path(HKEY h, const WCHAR *name, char *p, BOOL *there)
{
	char n[1024];
	LSTATUS e = where(h, p);
	if (e) return e;
	if (encode(name ? name : L"", name ? lstrlenW(name) : 0, n, sizeof n) < 0) return ERROR_INVALID_PARAMETER;
	*there = find(p, n, TRUE);
	SIZE_T k = strlen(p);
	_snprintf(p + k, PATHMAX - k, "/=%s", n);
	return 0;
}

/* type and data; the data on the heap */
static LSTATUS value_read(const char *p, DWORD *type, BYTE **data, DWORD *len)
{
	struct lxstat s;
	int fd = (int)lx(LX_open, p, 0x80000, 0);
	if (fd < 0) return lxerror(fd);
	lx(LX_fstat, fd, &s);
	BYTE *b = alloc(s.size + 8);
	LONG_PTR n = b ? lx(LX_read, fd, b, s.size) : 0;
	lx(LX_close, fd);
	if (n < 4) { release(b); return ERROR_REGISTRY_CORRUPT; }
	*type = *(DWORD *)b;
	*len = (DWORD)n - 4;
	memmove(b, b + 4, *len + 4);            /* two zeros of 16 bits follow the data */
	*data = b;
	return 0;
}
static BOOL is_text(DWORD t) { return t == REG_SZ || t == REG_EXPAND_SZ || t == REG_MULTI_SZ; }
static LSTATUS to_ansi(DWORD type, BYTE **data, DWORD *len)
{
	if (!is_text(type) || !*len) return 0;
	int n = WideCharToMultiByte(CP_ACP, 0, (WCHAR *)*data, *len / 2, NULL, 0, NULL, NULL);
	BYTE *b = alloc(n + 4);
	if (!b) return ERROR_NOT_ENOUGH_MEMORY;
	WideCharToMultiByte(CP_ACP, 0, (WCHAR *)*data, *len / 2, (char *)b, n, NULL, NULL);
	release(*data);
	*data = b;
	*len = n;
	return 0;
}
static LSTATUS give(BYTE *d, DWORD len, void *out, DWORD *max)
{
	LSTATUS e = 0;
	if (out && !max) e = ERROR_INVALID_PARAMETER;
	else if (out && *max < len) e = ERROR_MORE_DATA;
	else if (out) memcpy(out, d, len);
	if (max) *max = len;
	release(d);
	return e;
}
static LSTATUS query(HKEY h, const WCHAR *name, DWORD *type, void *out, DWORD *max, BOOL ansi)
{
	char p[PATHMAX];
	BOOL there;
	DWORD t, n;
	BYTE *d;
	LSTATUS e = value_path(h, name, p, &there);
	if (e) return e;
	if (!there) return ERROR_FILE_NOT_FOUND;
	if ((e = value_read(p, &t, &d, &n))) return e;
	if (ansi && (e = to_ansi(t, &d, &n))) { release(d); return e; }
	if (type) *type = t;
	return give(d, n, out, max);
}
EXPORT LSTATUS WINAPI RegQueryValueExW(HKEY h, LPCWSTR sub, LPDWORD z, LPDWORD type, LPBYTE out, LPDWORD max) { (void)z; return query(h, sub, type, out, max, FALSE); }
EXPORT LSTATUS WINAPI RegQueryValueExA(HKEY h, LPCSTR sub, LPDWORD z, LPDWORD type, LPBYTE out, LPDWORD max) { (void)z; VIA(query(h, w, type, out, max, TRUE)); }

EXPORT LSTATUS WINAPI RegGetValueW(HKEY h, LPCWSTR sub, LPCWSTR name, DWORD flags, LPDWORD type, PVOID out, LPDWORD max)
{
	HKEY k;
	DWORD t = REG_NONE, room = max ? *max : 0;
	static const BYTE bit[] = { [REG_NONE] = 1, [REG_SZ] = 2, [REG_EXPAND_SZ] = 4, [REG_BINARY] = 8, [REG_DWORD] = 16, [REG_MULTI_SZ] = 32, [REG_QWORD] = 64 };
	LSTATUS e = RegOpenKeyExW(h, sub, 0, KEY_READ, &k);
	if (e) return e;
	e = query(k, name, &t, out, max, FALSE);
	RegCloseKey(k);
	if (e && e != ERROR_MORE_DATA) return e;
	if (type) *type = t;
	if ((flags & 0xffff) != 0xffff && !(t < COUNT(bit) && flags & bit[t])) return ERROR_UNSUPPORTED_TYPE;
	/* a string always gets its end, also when it was stored without */
	if (!e && out && (t == REG_SZ || t == REG_EXPAND_SZ) && (*max < 2 || ((WCHAR *)out)[*max / 2 - 1])) {
		if (*max + 2 > room) { *max += 2; return ERROR_MORE_DATA; }
		((WCHAR *)out)[*max / 2] = 0;
		*max += 2;
	}
	if (!e && t == REG_EXPAND_SZ && !(flags & RRF_NOEXPAND) && out) {
		WCHAR *w = alloc(*max + 2);
		if (!w) return ERROR_NOT_ENOUGH_MEMORY;
		memcpy(w, out, *max);
		DWORD n = ExpandEnvironmentStringsW(w, out, room / 2);
		release(w);
		*max = n * 2;
		if (n * 2 > room) e = ERROR_MORE_DATA;
	}
	return e;
}

static LSTATUS set(HKEY h, const WCHAR *name, DWORD type, const void *data, DWORD len)
{
	char p[PATHMAX], t[PATHMAX];
	static LONG count;
	BOOL there;
	LSTATUS e = value_path(h, name, p, &there);
	if (e) return e;
	char *slash = p + strlen(p);
	while (*slash != '/') slash--;
	_snprintf(t, sizeof t, "%.*s/.new-%u-%u", (int)(slash - p), p, GetCurrentProcessId(), (UINT)InterlockedIncrement(&count));
	int fd = (int)lx(LX_open, t, 0x800C1 /* O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC */, 0600);
	if (fd < 0) return lxerror(fd);
	LONG_PTR r = lx(LX_write, fd, &type, 4);
	if (r == 4) r = len ? lx(LX_write, fd, data, len) : 0;
	lx(LX_close, fd);
	if (r != (LONG_PTR)len) { lx(LX_unlink, t); return r < 0 ? lxerror(r) : ERROR_DISK_FULL; }
	r = lx(LX_rename, t, p);
	if (r < 0) { lx(LX_unlink, t); return lxerror(r); }
	return 0;
}
EXPORT LSTATUS WINAPI RegSetValueExW(HKEY h, LPCWSTR sub, DWORD z, DWORD type, CONST BYTE *d, DWORD n) { (void)z; if (n && !d) return ERROR_INVALID_PARAMETER; return set(h, sub, type, d, n); }
static LSTATUS set_ansi(HKEY h, const WCHAR *name, DWORD type, const BYTE *d, DWORD n)
{
	if (!is_text(type) || !n) return set(h, name, type, d, n);
	int k = MultiByteToWideChar(CP_ACP, 0, (char *)d, n, NULL, 0);
	WCHAR *t = alloc(k * 2 + 2);
	if (!t) return ERROR_NOT_ENOUGH_MEMORY;
	MultiByteToWideChar(CP_ACP, 0, (char *)d, n, t, k);
	LSTATUS e = set(h, name, type, t, k * 2);
	release(t);
	return e;
}
EXPORT LSTATUS WINAPI RegSetValueExA(HKEY h, LPCSTR sub, DWORD z, DWORD type, CONST BYTE *d, DWORD n) { (void)z; if (n && !d) return ERROR_INVALID_PARAMETER; VIA(set_ansi(h, w, type, d, n)); }
EXPORT LSTATUS WINAPI RegSetKeyValueW(HKEY h, LPCWSTR sub, LPCWSTR name, DWORD type, LPCVOID d, DWORD n)
{
	HKEY k;
	LSTATUS e = RegCreateKeyW(h, sub, &k);
	if (!e) { e = set(k, name, type, d, n); RegCloseKey(k); }
	return e;
}
EXPORT LSTATUS WINAPI RegDeleteValueW(HKEY h, LPCWSTR sub)
{
	char p[PATHMAX];
	BOOL there;
	LSTATUS e = value_path(h, sub, p, &there);
	if (e) return e;
	if (!there) return ERROR_FILE_NOT_FOUND;
	LONG_PTR r = lx(LX_unlink, p);
	return r < 0 ? lxerror(r) : 0;
}
EXPORT LSTATUS WINAPI RegDeleteValueA(HKEY h, LPCSTR sub) { VIA(RegDeleteValueW(h, w)); }

/*
 * What programs look up about the system itself: that there is TCP/IP, which
 * version this is, where programs lie. Written once for each drive C:; the mark
 * is made last, and a second process doing the same at the same time writes the
 * same values.
 */
/* HARDWARE: the processors, written again when they are others than last time */
static void cpus(void)
{
	SYSTEM_INFO si;
	ULONG a, b, c, d, sig, mhz, id[13] = { 0 }, brand[13] = { 0 };
	char mark[1300], now[128], old[128];
	WCHAR name[100], t[128];
	GetSystemInfo(&si);
#define CPUID(n) __asm__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(n), "c"(0))
	CPUID(0); id[0] = b; id[1] = d; id[2] = c;
	CPUID(0x80000000u);
	if (a >= 0x80000004u) for (ULONG i = 0; i < 3; i++) { CPUID(0x80000002u + i); brand[i * 4] = a; brand[i * 4 + 1] = b; brand[i * 4 + 2] = c; brand[i * 4 + 3] = d; }
	CPUID(1); sig = a;
	_snprintf(now, sizeof now, "%lu %lx %s", si.dwNumberOfProcessors, sig, (char *)brand);
	_snprintf(mark, sizeof mark, "%s/.hardware", base());
	LONG_PTR n = lx(LX_readlink, mark, old, sizeof old - 1);
	if (n > 0) { old[n] = 0; if (!lstrcmpA(old, now)) return; }
	/* what the system says now; the most it can do is not told everywhere */
	const char *m = NULL;
	char *info = slurp("/proc/cpuinfo", NULL);
	for (const char *p = info; p && *p && !m; p++) { int i = 0; while (i < 7 && p[i] == "cpu MHz"[i]) i++; if (i == 7) m = p; }
	for (mhz = 0; m && *m && *m != '\n' && *m != '.'; m++) if (*m >= '0' && *m <= '9') mhz = mhz * 10 + *m - '0';
	if (info) release(info);
	RegDeleteTreeW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor");
	ULONG fam = (sig >> 8 & 15) + ((sig >> 8 & 15) == 15 ? sig >> 20 & 255 : 0), mod = (sig >> 4 & 15) | (((sig >> 8 & 15) == 15 || (sig >> 8 & 15) == 6) ? sig >> 12 & 0xf0 : 0);
	for (ULONG i = 0; i < si.dwNumberOfProcessors; i++) {
		HKEY k;
		char s[100];
		_snprintf(s, sizeof s, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\%lu", i);
		MultiByteToWideChar(CP_UTF8, 0, s, -1, name, COUNT(name));
		if (RegCreateKeyW(HKEY_LOCAL_MACHINE, name, &k)) return;
		set(k, L"~MHz", REG_DWORD, &mhz, 4);
#define TEXT_VALUE(key, s) set(k, key, REG_SZ, t, MultiByteToWideChar(CP_UTF8, 0, s, -1, t, COUNT(t)) * 2)
		TEXT_VALUE(L"ProcessorNameString", (char *)brand);
		TEXT_VALUE(L"VendorIdentifier", (char *)id);
		_snprintf(s, sizeof s, "%s Family %lu Model %lu Stepping %lu", id[0] == 0x756e6547 ? "Intel64" : "AMD64", fam, mod, sig & 15);
		TEXT_VALUE(L"Identifier", s);
		RegCloseKey(k);
	}
	lx(LX_unlink, mark);
	lx(LX_symlink, now, mark);
}

static void seed(void)
{
	static const struct { const WCHAR *key, *name, *text; DWORD num; } v[] = {
		{ L"SYSTEM\\CurrentControlSet\\Services\\Tcpip\\Parameters", L"NameServer", L"", 0 },
		{ L"SYSTEM\\CurrentControlSet\\Services\\Tcpip\\Parameters", L"Domain", L"", 0 },
#define NT L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion"
		{ NT, L"ProductName", L"Windows 10 Pro", 0 }, { NT, L"CurrentVersion", L"6.3", 0 }, { NT, L"CurrentBuild", L"19045", 0 }, { NT, L"CurrentBuildNumber", L"19045", 0 },
		{ NT, L"InstallationType", L"Client", 0 }, { NT, L"SystemRoot", L"C:\\windows", 0 }, { NT, L"CurrentMajorVersionNumber", NULL, 10 }, { NT, L"CurrentMinorVersionNumber", NULL, 0 },
#undef NT
		{ L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion", L"ProgramFilesDir", L"C:\\Program Files", 0 }, { L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion", L"CommonFilesDir", L"C:\\Program Files\\Common Files", 0 },
#define CV L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion"
		{ CV, L"ProgramW6432Dir", L"C:\\Program Files", 0 }, { CV, L"CommonW6432Dir", L"C:\\Program Files\\Common Files", 0 },
		{ CV, L"ProgramFilesDir (x86)", L"C:\\Program Files (x86)", 0 }, { CV, L"CommonFilesDir (x86)", L"C:\\Program Files (x86)\\Common Files", 0 },
#undef CV
	};
	static LONG state;                      /* 1: this process has looked, and its own calls below pass */
	char mark[1300];
	if (InterlockedExchange(&state, 1)) return;
	_snprintf(mark, sizeof mark, "%s/.system-2", base());
	cpus();
	if (!lx(LX_access, mark, 0)) return;
	for (ULONG i = 0; i < COUNT(v); i++) {
		HKEY k;
		if (RegCreateKeyW(HKEY_LOCAL_MACHINE, v[i].key, &k)) return;
		if (v[i].text) set(k, v[i].name, REG_SZ, v[i].text, lstrlenW(v[i].text) * 2 + 2); else set(k, v[i].name, REG_DWORD, &v[i].num, 4);
		RegCloseKey(k);
	}
	int fd = (int)lx(LX_open, mark, 0x80041 /* O_WRONLY | O_CREAT | O_CLOEXEC */, 0600);
	if (fd >= 0) lx(LX_close, fd);
}

/* ---- listing ------------------------------------------------------------------------------------------------ */

/* entry i of a key, decoded; the encoded name stays in enc */
static LSTATUS nth(HKEY h, DWORD i, BOOL value, WCHAR *name, int *n, char *p, char *enc)
{
	LSTATUS e = where(h, p);
	const char *s = NULL;
	if (e) return e;
	struct list *l = alloc(sizeof *l);
	if (!l) return ERROR_NOT_ENOUGH_MEMORY;
	if (list_open(l, p)) {
		do s = list_next(l, value); while (s && i--);
		if (s) { *n = decode(s, name, 256); lstrcpynA(enc, s, 256); }
		list_close(l);
	}
	release(l);
	return s ? 0 : ERROR_NO_MORE_ITEMS;
}
static LSTATUS put_name(const WCHAR *w, int n, void *out, DWORD *max, BOOL ansi)
{
	char a[1024];
	if (ansi) { n = n ? WideCharToMultiByte(CP_ACP, 0, w, n, a, sizeof a - 1, NULL, NULL) : 0; a[n] = 0; }
	if (!out || !max) return ERROR_INVALID_PARAMETER;
	if (*max <= (DWORD)n) return ERROR_MORE_DATA;
	memcpy(out, ansi ? (void *)a : (void *)w, (n + 1) * (ansi ? 1 : 2));
	*max = n;
	return 0;
}
static void put_time(const char *p, FILETIME *t)
{
	struct lxstat s;
	if (!t || lx(LX_stat, p, &s) < 0) return;
	LONG64 v = s.mt * 10000000 + s.mtn / 100 + 116444736000000000ll;
	*t = (FILETIME){ (DWORD)v, (DWORD)(v >> 32) };
}
static LSTATUS enum_key(HKEY h, DWORD i, void *out, DWORD *max, FILETIME *t, BOOL ansi)
{
	WCHAR w[256];
	char p[PATHMAX], enc[256];
	int n;
	LSTATUS e = nth(h, i, FALSE, w, &n, p, enc);
	if (e) return e;
	SIZE_T k = strlen(p);
	_snprintf(p + k, PATHMAX - k, "/%s", enc);
	put_time(p, t);
	return put_name(w, n, out, max, ansi);
}
EXPORT LSTATUS WINAPI RegEnumKeyExW(HKEY h, DWORD i, LPWSTR out, LPDWORD max, LPDWORD z, LPWSTR cls, LPDWORD ncls, PFILETIME t) { (void)z; if (cls && ncls && *ncls) { *cls = 0; *ncls = 0; } return enum_key(h, i, out, max, t, FALSE); }
EXPORT LSTATUS WINAPI RegEnumKeyExA(HKEY h, DWORD i, LPSTR out, LPDWORD max, LPDWORD z, LPSTR cls, LPDWORD ncls, PFILETIME t) { (void)z; if (cls && ncls && *ncls) { *cls = 0; *ncls = 0; } return enum_key(h, i, out, max, t, TRUE); }
EXPORT LSTATUS WINAPI RegEnumKeyW(HKEY h, DWORD i, LPWSTR out, DWORD max) { return enum_key(h, i, out, &max, NULL, FALSE); }
EXPORT LSTATUS WINAPI RegEnumKeyA(HKEY h, DWORD i, LPSTR out, DWORD max) { return enum_key(h, i, out, &max, NULL, TRUE); }

static LSTATUS enum_value(HKEY h, DWORD i, void *out, DWORD *max, DWORD *type, void *data, DWORD *dmax, BOOL ansi)
{
	WCHAR w[256];
	char p[PATHMAX], enc[256];
	int n;
	DWORD t, len;
	BYTE *d;
	LSTATUS e = nth(h, i, TRUE, w, &n, p, enc);
	if (e) return e;
	SIZE_T k = strlen(p);
	_snprintf(p + k, PATHMAX - k, "/=%s", enc);
	if ((e = value_read(p, &t, &d, &len))) return e;
	if (ansi && (e = to_ansi(t, &d, &len))) { release(d); return e; }
	if ((e = put_name(w, n, out, max, ansi))) { release(d); return e; }
	if (type) *type = t;
	return give(d, len, data, dmax);
}
EXPORT LSTATUS WINAPI RegEnumValueW(HKEY h, DWORD i, LPWSTR out, LPDWORD max, LPDWORD z, LPDWORD type, LPBYTE d, LPDWORD dmax) { (void)z; return enum_value(h, i, out, max, type, d, dmax, FALSE); }
EXPORT LSTATUS WINAPI RegEnumValueA(HKEY h, DWORD i, LPSTR out, LPDWORD max, LPDWORD z, LPDWORD type, LPBYTE d, LPDWORD dmax) { (void)z; return enum_value(h, i, out, max, type, d, dmax, TRUE); }

static LSTATUS info(HKEY h, DWORD *keys, DWORD *maxkey, DWORD *vals, DWORD *maxname, DWORD *maxdata, FILETIME *t)
{
	char p[PATHMAX], f[PATHMAX];
	DWORD v[5] = { 0 };
	WCHAR w[256];
	const char *s;
	LSTATUS e = where(h, p);
	if (e) return e;
	struct list *l = alloc(sizeof *l);
	if (!l) return ERROR_NOT_ENOUGH_MEMORY;
	for (int pass = 0; pass < 2; pass++) if (list_open(l, p)) {
		while ((s = list_next(l, pass))) {
			DWORD n = decode(s, w, 256);
			v[pass * 2]++;
			if (n > v[pass * 2 + 1]) v[pass * 2 + 1] = n;
			struct lxstat st;
			_snprintf(f, sizeof f, "%s/=%s", p, s);
			if (pass && lx(LX_stat, f, &st) >= 0 && st.size >= 4 && (DWORD)st.size - 4 > v[4]) v[4] = (DWORD)st.size - 4;
		}
		list_close(l);
	}
	release(l);
	if (keys) *keys = v[0];
	if (maxkey) *maxkey = v[1];
	if (vals) *vals = v[2];
	if (maxname) *maxname = v[3];
	if (maxdata) *maxdata = v[4];
	put_time(p, t);
	return 0;
}
EXPORT LSTATUS WINAPI RegQueryInfoKeyW(HKEY h, LPWSTR cls, LPDWORD ncls, LPDWORD z, LPDWORD keys, LPDWORD maxkey, LPDWORD maxcls, LPDWORD vals, LPDWORD maxname, LPDWORD maxdata, LPDWORD sd, PFILETIME t)
{
	(void)z;
	if (cls && ncls && *ncls) *cls = 0;
	if (ncls) *ncls = 0;
	if (maxcls) *maxcls = 0;
	if (sd) *sd = 0;
	return info(h, keys, maxkey, vals, maxname, maxdata, t);
}
EXPORT LSTATUS WINAPI RegQueryInfoKeyA(HKEY h, LPSTR cls, LPDWORD ncls, LPDWORD z, LPDWORD keys, LPDWORD maxkey, LPDWORD maxcls, LPDWORD vals, LPDWORD maxname, LPDWORD maxdata, LPDWORD sd, PFILETIME t)
{
	if (cls && ncls && *ncls) *cls = 0;
	return RegQueryInfoKeyW(h, NULL, ncls, z, keys, maxkey, maxcls, vals, maxname, maxdata, sd, t);
}

/* ---- being told of changes: inotify ------------------------------------------------------------------------------ */

struct watch { int fd; HANDLE event; };
static void watch_tree(int fd, char *p, BOOL deep, ULONG mask)
{
	SIZE_T n = strlen(p);
	struct list *l;
	const char *s;
	lx(LX_inotify_add_watch, fd, p, mask);
	if (!deep || !(l = alloc(sizeof *l))) return;
	if (list_open(l, p)) {
		while ((s = list_next(l, FALSE))) { _snprintf(p + n, PATHMAX - n, "/%s", s); watch_tree(fd, p, TRUE, mask); p[n] = 0; }
		list_close(l);
	}
	release(l);
}
static DWORD WINAPI watcher(LPVOID a)
{
	struct watch w = *(struct watch *)a;
	BYTE b[4096];
	release(a);
	while (lx(LX_read, w.fd, b, sizeof b) == -4) ;
	lx(LX_close, w.fd);
	if (w.event) { SetEvent(w.event); CloseHandle(w.event); }
	return 0;
}
EXPORT LSTATUS WINAPI RegNotifyChangeKeyValue(HKEY h, WINBOOL deep, DWORD filter, HANDLE event, WINBOOL async)
{
	char p[PATHMAX];
	LSTATUS e = where(h, p);
	/* a new value comes by rename, a key by mkdir */
	ULONG mask = (filter & (REG_NOTIFY_CHANGE_LAST_SET | REG_NOTIFY_CHANGE_NAME) ? 0x80 | 0x100 | 0x200 : 0) | 0x400;
	if (e) return e;
	if (async && !event) return ERROR_INVALID_PARAMETER;
	struct watch *w = alloc(sizeof *w);
	if (!w) return ERROR_NOT_ENOUGH_MEMORY;
	w->fd = (int)lx(LX_inotify_init1, 0x80000);
	if (w->fd < 0) { release(w); return ERROR_NO_SYSTEM_RESOURCES; }
	watch_tree(w->fd, p, deep, mask);
	if (!async) { watcher(w); return 0; }
	HANDLE t;
	if (!DuplicateHandle(GetCurrentProcess(), event, GetCurrentProcess(), &w->event, 0, FALSE, DUPLICATE_SAME_ACCESS) || !(t = CreateThread(NULL, 0, watcher, w, 0, NULL))) {
		lx(LX_close, w->fd);
		release(w);
		return ERROR_INVALID_HANDLE;
	}
	CloseHandle(t);
	return 0;
}

EXPORT LSTATUS WINAPI RegGetValueA(HKEY h, LPCSTR sub, LPCSTR name, DWORD f, LPDWORD type, PVOID out, LPDWORD max)
{
	WCHAR *k = wide(sub), *v = wide(name), *b = NULL;
	DWORD t = REG_NONE, n = 0, room = max ? *max : 0, need;
	LSTATUS e = out && !max ? ERROR_INVALID_PARAMETER : RegGetValueW(h, k, v, f & ~RRF_ZEROONFAILURE, &t, NULL, &n);
	if (!e && t != REG_SZ && t != REG_EXPAND_SZ && t != REG_MULTI_SZ) e = RegGetValueW(h, k, v, f, &t, out, max);
	else if (!e) {
		/* it may grow meanwhile */
		do { if (b) release(b); if (!(b = alloc(n + 2))) { e = ERROR_NOT_ENOUGH_MEMORY; break; } } while ((e = RegGetValueW(h, k, v, f & ~RRF_ZEROONFAILURE, &t, b, &n)) == ERROR_MORE_DATA);
		if (!e) {
			need = n / 2 ? WideCharToMultiByte(CP_ACP, 0, b, n / 2, NULL, 0, NULL, NULL) : 0;
			if (out && need > room) e = ERROR_MORE_DATA;
			else if (out && need) WideCharToMultiByte(CP_ACP, 0, b, n / 2, out, need, NULL, NULL);
			if (max) *max = need;
		}
	}
	if (e && out && f & RRF_ZEROONFAILURE) memset(out, 0, room);
	if (type && (!e || e == ERROR_MORE_DATA)) *type = t;
	if (b) release(b);
	release(k);
	release(v);
	return e;
}

/* ---- other computers, and keys as files ------------------------------------------------------------------------- */

/* only this computer can be reached: no name, or its own */
EXPORT LSTATUS WINAPI RegConnectRegistryW(LPCWSTR m, HKEY h, PHKEY out)
{
	WCHAR me[MAX_COMPUTERNAME_LENGTH + 1];
	DWORD n = MAX_COMPUTERNAME_LENGTH + 1;
	if (!out) return ERROR_INVALID_PARAMETER;
	*out = NULL;
	if (m && m[0] == '\\' && m[1] == '\\') m += 2;
	if (m && *m && (!GetComputerNameW(me, &n) || lstrcmpiW(m, me))) return ERROR_BAD_NETPATH;
	if (h != HKEY_LOCAL_MACHINE && h != HKEY_USERS && h != HKEY_PERFORMANCE_DATA && !((!m || !*m) && (h == HKEY_CURRENT_USER || h == HKEY_CLASSES_ROOT || h == HKEY_CURRENT_CONFIG))) return ERROR_INVALID_HANDLE;
	*out = h;
	return 0;
}
EXPORT LSTATUS WINAPI RegConnectRegistryA(LPCSTR m, HKEY h, PHKEY out) { WCHAR *w = wide(m); LSTATUS e = RegConnectRegistryW(w, h, out); release(w); return e; }
/* these ask for the privileges to back up and to restore, which nobody has here (sec.c) */
EXPORT LSTATUS WINAPI RegLoadKeyW(HKEY h, LPCWSTR k, LPCWSTR f) { (void)h; (void)k; (void)f; return ERROR_PRIVILEGE_NOT_HELD; }
EXPORT LSTATUS WINAPI RegLoadKeyA(HKEY h, LPCSTR k, LPCSTR f) { (void)h; (void)k; (void)f; return ERROR_PRIVILEGE_NOT_HELD; }
EXPORT LSTATUS WINAPI RegUnLoadKeyW(HKEY h, LPCWSTR k) { (void)h; (void)k; return ERROR_PRIVILEGE_NOT_HELD; }
EXPORT LSTATUS WINAPI RegUnLoadKeyA(HKEY h, LPCSTR k) { (void)h; (void)k; return ERROR_PRIVILEGE_NOT_HELD; }
EXPORT LSTATUS WINAPI RegSaveKeyW(HKEY h, LPCWSTR f, CONST LPSECURITY_ATTRIBUTES a) { (void)h; (void)f; (void)a; return ERROR_PRIVILEGE_NOT_HELD; }
EXPORT LSTATUS WINAPI RegSaveKeyA(HKEY h, LPCSTR f, CONST LPSECURITY_ATTRIBUTES a) { (void)h; (void)f; (void)a; return ERROR_PRIVILEGE_NOT_HELD; }
