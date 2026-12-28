/* SPDX-License-Identifier: EUPL-1.2 */
/* path.c: full, short and long paths, system directories, drives and volumes, temporary files */
#include "k32.h"

void wtmp_set(struct wtmp *t, const char *s)
{
	t->s = NULL;
	if (!s) return;
	SIZE_T n = strlen(s) + 1;
	SIZE_T k = RtxToWide(0, s, n, t->b, COUNT(t->b), NULL);
	t->s = t->b;
	if (k != ~(SIZE_T)0) return;
	k = RtxToWide(0, s, n, NULL, 0, NULL);
	t->s = mem_get(k * 2);
	RtxToWide(0, s, n, t->s, k, NULL);
}

DWORD to_ansi(const WCHAR *w, SIZE_T n, char *out, DWORD max)
{
	SIZE_T k = RtxFromWide(0, w, n, NULL, 0, NULL, FALSE, NULL);
	if (k + 1 > max) { if (max) out[0] = 0; return k + 1; }
	RtxFromWide(0, w, n, out, k, NULL, FALSE, NULL);
	out[k] = 0;
	return k;
}

/* copies a result with the usual rules: length, or the size needed */
static DWORD give(const WCHAR *s, SIZE_T n, WCHAR *out, DWORD max)
{
	if (n + 1 > max) return n + 1;
	memmove(out, s, n * 2);
	out[n] = 0;
	return n;
}

EXPORT DWORD WINAPI GetFullPathNameW(LPCWSTR s, DWORD max, LPWSTR out, LPWSTR *file)
{
	if (!s || !*s) { if (file) *file = NULL; set_error(ERROR_INVALID_NAME); return 0; }
	return RtlGetFullPathName_U(s, max > 0x3fffffff ? 0x7ffffffe : max * 2, out, file) / 2;
}
EXPORT DWORD WINAPI GetFullPathNameA(LPCSTR s, DWORD max, LPSTR out, LPSTR *file)
{
	WTMP(w, s);
	WCHAR t[4096], *f;
	DWORD n = GetFullPathNameW(w.s, COUNT(t), t, &f);
	if (file) *file = NULL;
	if (!n || n >= COUNT(t)) return n;
	DWORD k = to_ansi(t, n, out, max);
	if (file && f && k < max) *file = out + RtxFromWide(0, t, f - t, NULL, 0, NULL, FALSE, NULL);
	return k;
}

EXPORT DWORD WINAPI GetCurrentDirectoryW(DWORD max, LPWSTR out) { return RtlGetCurrentDirectory_U(max > 32767 ? 65534 : max * 2, out) / 2; }
EXPORT DWORD WINAPI GetCurrentDirectoryA(DWORD max, LPSTR out) { WCHAR w[2048]; DWORD n = GetCurrentDirectoryW(COUNT(w), w); return to_ansi(w, n, out, max); }
EXPORT WINBOOL WINAPI SetCurrentDirectoryW(LPCWSTR s) { UNICODE_STRING u; RtlInitUnicodeString(&u, s); return good(RtlSetCurrentDirectory_U(&u)); }
EXPORT WINBOOL WINAPI SetCurrentDirectoryA(LPCSTR s) { WTMP(w, s); return SetCurrentDirectoryW(w.s); }

/* there are no 8.3 names; the long form has the case of the directory entries */
EXPORT DWORD WINAPI GetShortPathNameW(LPCWSTR s, LPWSTR out, DWORD max) { if (GetFileAttributesW(s) == INVALID_FILE_ATTRIBUTES) return 0; return give(s, wcslen(s), out, max); }
EXPORT DWORD WINAPI GetShortPathNameA(LPCSTR s, LPSTR out, DWORD max) { WTMP(w, s); if (GetFileAttributesW(w.s) == INVALID_FILE_ATTRIBUTES) return 0; return to_ansi(w.s, wcslen(w.s), out, max); }
EXPORT DWORD WINAPI GetLongPathNameW(LPCWSTR s, LPWSTR out, DWORD max)
{
	WCHAR t[2048];
	SIZE_T n = wcslen(s), i = 0;
	WIN32_FIND_DATAW d;
	if (n >= COUNT(t)) { set_error(ERROR_FILENAME_EXCED_RANGE); return 0; }
	if (GetFileAttributesW(s) == INVALID_FILE_ATTRIBUTES) return 0;
	wcscpy(t, s);
	if (t[0] && t[1] == ':') i = 2;
	else if (t[0] == '\\' && t[1] == '\\' && t[2] == '?') i = 6;
	while (i < n) {
		while (t[i] == '\\' || t[i] == '/') i++;
		SIZE_T e = i;
		while (t[e] && t[e] != '\\' && t[e] != '/') e++;
		if (e == i) break;
		WCHAR c = t[e];
		t[e] = 0;
		if (wcscmp(t + i, L".") && wcscmp(t + i, L"..")) {
			HANDLE h = FindFirstFileW(t, &d);
			if (h == INVALID_HANDLE_VALUE) return 0;
			FindClose(h);
			if (wcslen(d.cFileName) == e - i) memcpy(t + i, d.cFileName, (e - i) * 2);
		}
		t[e] = c;
		i = e;
	}
	return give(t, n, out, max);
}
EXPORT DWORD WINAPI GetLongPathNameA(LPCSTR s, LPSTR out, DWORD max) { WTMP(w, s); WCHAR t[2048]; DWORD n = GetLongPathNameW(w.s, t, COUNT(t)); return n ? to_ansi(t, n, out, max) : 0; }

/* ---- system directories --------------------------------------------------------------------------- */

static const WCHAR windir[] = L"C:\\windows", sysdir[] = L"C:\\windows\\system32";
EXPORT UINT WINAPI GetSystemDirectoryW(LPWSTR out, UINT max) { return give(sysdir, COUNT(sysdir) - 1, out, max); }
EXPORT UINT WINAPI GetSystemDirectoryA(LPSTR out, UINT max) { return to_ansi(sysdir, COUNT(sysdir) - 1, out, max); }
EXPORT UINT WINAPI GetWindowsDirectoryW(LPWSTR out, UINT max) { return give(windir, COUNT(windir) - 1, out, max); }
EXPORT UINT WINAPI GetWindowsDirectoryA(LPSTR out, UINT max) { return to_ansi(windir, COUNT(windir) - 1, out, max); }
EXPORT UINT WINAPI GetSystemWindowsDirectoryW(LPWSTR out, UINT max) { return GetWindowsDirectoryW(out, max); }
EXPORT UINT WINAPI GetSystemWindowsDirectoryA(LPSTR out, UINT max) { return GetWindowsDirectoryA(out, max); }

EXPORT DWORD WINAPI GetTempPathW(DWORD max, LPWSTR out)
{
	static const WCHAR *const vars[] = { L"TMP", L"TEMP", L"USERPROFILE" };
	WCHAR t[MAX_PATH * 2], full[MAX_PATH * 2];
	for (int i = 0; i < 3; i++) {
		DWORD n = GetEnvironmentVariableW(vars[i], t, COUNT(t));
		if (!n || n >= COUNT(t)) continue;
		n = GetFullPathNameW(t, COUNT(full) - 1, full, NULL);
		if (n && full[n - 1] != '\\') { full[n++] = '\\'; full[n] = 0; }
		return give(full, n, out, max);
	}
	return give(L"C:\\windows\\temp\\", 16, out, max);
}
EXPORT DWORD WINAPI GetTempPathA(DWORD max, LPSTR out) { WCHAR w[MAX_PATH * 2]; DWORD n = GetTempPathW(COUNT(w), w); return to_ansi(w, n, out, max); }
EXPORT DWORD WINAPI GetTempPath2W(DWORD max, LPWSTR out) { return GetTempPathW(max, out); }
EXPORT DWORD WINAPI GetTempPath2A(DWORD max, LPSTR out) { return GetTempPathA(max, out); }

EXPORT UINT WINAPI GetTempFileNameW(LPCWSTR dir, LPCWSTR pre, UINT unique, LPWSTR out)
{
	static const char hex[] = "0123456789abcdef";
	SIZE_T n = wcslen(dir);
	UINT v = unique & 0xffff, tries = 0;
	if (n > MAX_PATH - 14) { set_error(ERROR_BUFFER_OVERFLOW); return 0; }
	memmove(out, dir, n * 2);
	if (n && out[n - 1] != '\\') out[n++] = '\\';
	for (int i = 0; pre && i < 3 && pre[i]; i++) out[n++] = pre[i];
	do {
		if (!unique) { USHORT r; RtxRandom(&r, 2); v = r ? r : 1; }
		SIZE_T k = n;
		for (int s = 12; s >= 0; s -= 4) if (v >> s || !s) out[k++] = hex[v >> s & 15];
		wcscpy(out + k, L".tmp");
		if (unique) return v;
		HANDLE h = CreateFileW(out, GENERIC_READ, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
		if (h != INVALID_HANDLE_VALUE) { CloseHandle(h); return v; }
		if (last_error() != ERROR_FILE_EXISTS && last_error() != ERROR_SHARING_VIOLATION) { if (last_error() == ERROR_PATH_NOT_FOUND) set_error(ERROR_DIRECTORY); return 0; }
	} while (++tries < 65536);
	return 0;
}
EXPORT UINT WINAPI GetTempFileNameA(LPCSTR dir, LPCSTR pre, UINT unique, LPSTR out)
{
	WTMP(d, dir); WTMP(p, pre);
	WCHAR w[MAX_PATH + 20];
	UINT r = GetTempFileNameW(d.s, p.s, unique, w);
	if (r) to_ansi(w, wcslen(w), out, MAX_PATH);
	return r;
}

/* ---- search -------------------------------------------------------------------------------------------- */

static BOOL exists(const WCHAR *p) { DWORD a = GetFileAttributesW(p); return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY); }

/* dirs: a list with ';' */
static DWORD search_in(const WCHAR *dirs, const WCHAR *name, const WCHAR *ext, DWORD max, WCHAR *out, WCHAR **file)
{
	WCHAR t[2048];
	SIZE_T l = wcslen(name), x = ext ? wcslen(ext) : 0;
	for (const WCHAR *p = dirs; *p; ) {
		const WCHAR *e = p;
		while (*e && *e != ';') e++;
		SIZE_T n = e - p;
		if (n > 1 && *p == '"' && p[n - 1] == '"') { p++; n -= 2; }
		if (n && n + l + x + 2 < COUNT(t)) {
			memcpy(t, p, n * 2);
			if (t[n - 1] != '\\' && t[n - 1] != '/') t[n++] = '\\';
			wcscpy(t + n, name);
			if (exists(t)) return GetFullPathNameW(t, max, out, file);
			if (ext && !wcschr(name, '.')) { wcscpy(t + n + l, ext); if (exists(t)) return GetFullPathNameW(t, max, out, file); }
		}
		p = *e ? e + 1 : e;
	}
	return 0;
}

EXPORT DWORD WINAPI SearchPathW(LPCWSTR path, LPCWSTR name, LPCWSTR ext, DWORD max, LPWSTR out, LPWSTR *file)
{
	WCHAR t[2048], *v;
	DWORD n;
	if (!name || !*name) { set_error(ERROR_INVALID_PARAMETER); return 0; }
	if (wcschr(name, '\\') || wcschr(name, '/') || name[1] == ':') {
		if (exists(name)) return GetFullPathNameW(name, max, out, file);
		if (ext && wcslen(name) + wcslen(ext) < COUNT(t)) { wcscpy(t, name); wcscat(t, ext); if (exists(t)) return GetFullPathNameW(t, max, out, file); }
		set_error(ERROR_FILE_NOT_FOUND);
		return 0;
	}
	if (path) { n = search_in(path, name, ext, max, out, file); if (!n) set_error(ERROR_FILE_NOT_FOUND); return n; }
	GetModuleFileNameW(NULL, t, COUNT(t));
	v = wcsrchr(t, '\\');
	if (v) *v = 0;
	if ((n = search_in(t, name, ext, max, out, file))) return n;
	GetCurrentDirectoryW(COUNT(t), t);
	if ((n = search_in(t, name, ext, max, out, file))) return n;
	if ((n = search_in(L"C:\\windows\\system32;C:\\windows", name, ext, max, out, file))) return n;
	n = GetEnvironmentVariableW(L"PATH", NULL, 0);
	if (n) {
		v = mem_get(n * 2);
		GetEnvironmentVariableW(L"PATH", v, n);
		n = search_in(v, name, ext, max, out, file);
		mem_put(v);
	}
	if (!n) set_error(ERROR_FILE_NOT_FOUND);
	return n;
}
EXPORT DWORD WINAPI SearchPathA(LPCSTR path, LPCSTR name, LPCSTR ext, DWORD max, LPSTR out, LPSTR *file)
{
	WTMP(p, path); WTMP(n, name); WTMP(e, ext);
	WCHAR t[2048], *f;
	DWORD k = SearchPathW(p.s, n.s, e.s, COUNT(t), t, &f);
	if (!k || k >= COUNT(t)) return 0;
	DWORD r = to_ansi(t, k, out, max);
	if (file && r < max) *file = f ? strrchr(out, '\\') + 1 : NULL;
	return r;
}
EXPORT WINBOOL WINAPI NeedCurrentDirectoryForExePathW(LPCWSTR name) { (void)name; return !GetEnvironmentVariableW(L"NoDefaultCurrentDirectoryInExePath", NULL, 0); }
EXPORT WINBOOL WINAPI NeedCurrentDirectoryForExePathA(LPCSTR name) { (void)name; return NeedCurrentDirectoryForExePathW(NULL); }
EXPORT WINBOOL WINAPI CheckNameLegalDOS8Dot3W(LPCWSTR name, LPSTR oem, DWORD n, PBOOL spaces, PBOOL legal) { (void)oem; (void)n; if (spaces) *spaces = wcschr(name, ' ') != NULL; *legal = wcslen(name) <= 12; return TRUE; }

/* ---- drives, volumes ---------------------------------------------------------------------------------------- */

EXPORT DWORD WINAPI GetLogicalDrives(void)
{
	static DWORD mask;
	WCHAR p[] = L"A:\\";
	if (mask) return mask;
	DWORD m = 0;
	for (int i = 2; i < 26; i++) { p[0] = 'A' + i; if (GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES) m |= 1u << i; }
	return mask = m;
}
EXPORT DWORD WINAPI GetLogicalDriveStringsW(DWORD max, LPWSTR out)
{
	DWORD m = GetLogicalDrives(), n = __builtin_popcount(m) * 4;
	if (n + 1 > max) return n + 1;
	for (int i = 0; i < 26; i++) if (m >> i & 1) { *out++ = 'A' + i; *out++ = ':'; *out++ = '\\'; *out++ = 0; }
	*out = 0;
	return n;
}
EXPORT DWORD WINAPI GetLogicalDriveStringsA(DWORD max, LPSTR out)
{
	WCHAR w[110];
	DWORD n = GetLogicalDriveStringsW(110, w);
	if (n + 1 > max) return n + 1;
	for (DWORD i = 0; i <= n; i++) out[i] = w[i];
	return n;
}

/* the root "X:\" of a path, or of the current drive */
static BOOL root_of(const WCHAR *s, WCHAR *root)
{
	WCHAR full[2048];
	if (!s) { if (!GetCurrentDirectoryW(COUNT(full), full)) return FALSE; }
	else if (!GetFullPathNameW(s, COUNT(full), full, NULL)) return FALSE;
	const WCHAR *f = full;
	if (!wcsncmp(f, L"\\\\?\\", 4)) f += 4;
	if (f[1] != ':') return fail(ERROR_INVALID_NAME);
	root[0] = f[0]; root[1] = ':'; root[2] = '\\'; root[3] = 0;
	return TRUE;
}

EXPORT UINT WINAPI GetDriveTypeW(LPCWSTR s)
{
	WCHAR r[4];
	if (!root_of(s, r)) return DRIVE_NO_ROOT_DIR;
	return GetFileAttributesW(r) == INVALID_FILE_ATTRIBUTES ? DRIVE_NO_ROOT_DIR : DRIVE_FIXED;
}
EXPORT UINT WINAPI GetDriveTypeA(LPCSTR s) { WTMP(w, s); return GetDriveTypeW(w.s); }

static HANDLE open_dir(const WCHAR *s)
{
	return CreateFileW(s, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
}

EXPORT WINBOOL WINAPI GetVolumeInformationByHandleW(HANDLE h, LPWSTR name, DWORD nname, LPDWORD serial, LPDWORD comp, LPDWORD flags, LPWSTR fs, DWORD nfs)
{
	BYTE b[600];
	FILE_FS_VOLUME_INFORMATION *v = (void *)b;
	FILE_FS_ATTRIBUTE_INFORMATION *a = (void *)b;
	IO_STATUS_BLOCK io;
	memset(b, 0, sizeof b);
	if (name || serial) {
		if (!good(NtQueryVolumeInformationFile(h, &io, v, sizeof b - 2, FileFsVolumeInformation))) return FALSE;
		if (serial) *serial = v->VolumeSerialNumber;
		if (name && give(v->VolumeLabel, v->VolumeLabelLength / 2, name, nname) >= nname && nname) return fail(ERROR_INSUFFICIENT_BUFFER);
	}
	if (comp || flags || fs) {
		if (!good(NtQueryVolumeInformationFile(h, &io, a, sizeof b - 2, FileFsAttributeInformation))) return FALSE;
		if (comp) *comp = a->MaximumComponentNameLength;
		if (flags) *flags = a->FileSystemAttributes;
		if (fs && give(a->FileSystemName, a->FileSystemNameLength / 2, fs, nfs) >= nfs && nfs) return fail(ERROR_INSUFFICIENT_BUFFER);
	}
	return TRUE;
}
EXPORT WINBOOL WINAPI GetVolumeInformationW(LPCWSTR root, LPWSTR name, DWORD nname, LPDWORD serial, LPDWORD comp, LPDWORD flags, LPWSTR fs, DWORD nfs)
{
	WCHAR r[4];
	if (!root_of(root, r)) return FALSE;
	HANDLE h = open_dir(r);
	if (h == INVALID_HANDLE_VALUE) return FALSE;
	BOOL ok = GetVolumeInformationByHandleW(h, name, nname, serial, comp, flags, fs, nfs);
	CloseHandle(h);
	return ok;
}
EXPORT WINBOOL WINAPI GetVolumeInformationA(LPCSTR root, LPSTR name, DWORD nname, LPDWORD serial, LPDWORD comp, LPDWORD flags, LPSTR fs, DWORD nfs)
{
	WTMP(r, root);
	WCHAR n[261], f[261];
	if (!GetVolumeInformationW(r.s, n, 261, serial, comp, flags, f, 261)) return FALSE;
	if (name) to_ansi(n, wcslen(n), name, nname);
	if (fs) to_ansi(f, wcslen(f), fs, nfs);
	return TRUE;
}
EXPORT WINBOOL WINAPI SetVolumeLabelW(LPCWSTR r, LPCWSTR n) { (void)r; (void)n; return fail(ERROR_ACCESS_DENIED); }

EXPORT WINBOOL WINAPI GetDiskFreeSpaceExW(LPCWSTR dir, PULARGE_INTEGER avail, PULARGE_INTEGER total, PULARGE_INTEGER free)
{
	FILE_FS_FULL_SIZE_INFORMATION s;
	IO_STATUS_BLOCK io;
	WCHAR cwd[2048];
	if (!dir) { GetCurrentDirectoryW(COUNT(cwd), cwd); dir = cwd; }
	HANDLE h = open_dir(dir);
	if (h == INVALID_HANDLE_VALUE) return FALSE;
	NTSTATUS st = NtQueryVolumeInformationFile(h, &io, &s, sizeof s, FileFsFullSizeInformation);
	CloseHandle(h);
	if (!good(st)) return FALSE;
	ULONG64 u = (ULONG64)s.SectorsPerAllocationUnit * s.BytesPerSector;
	if (avail) avail->QuadPart = s.CallerAvailableAllocationUnits.QuadPart * u;
	if (total) total->QuadPart = s.TotalAllocationUnits.QuadPart * u;
	if (free) free->QuadPart = s.ActualAvailableAllocationUnits.QuadPart * u;
	return TRUE;
}
EXPORT WINBOOL WINAPI GetDiskFreeSpaceExA(LPCSTR dir, PULARGE_INTEGER a, PULARGE_INTEGER t, PULARGE_INTEGER f) { WTMP(w, dir); return GetDiskFreeSpaceExW(w.s, a, t, f); }
EXPORT WINBOOL WINAPI GetDiskFreeSpaceW(LPCWSTR root, LPDWORD spc, LPDWORD bps, LPDWORD freec, LPDWORD totalc)
{
	ULARGE_INTEGER a, t;
	if (!GetDiskFreeSpaceExW(root, &a, &t, NULL)) return FALSE;
	/* the counts are 32 bits: larger clusters for large disks */
	DWORD s = 8;
	while (t.QuadPart / (s * 512ull) > 0x7fffffff) s *= 2;
	if (spc) *spc = s;
	if (bps) *bps = 512;
	if (freec) *freec = a.QuadPart / (s * 512ull);
	if (totalc) *totalc = t.QuadPart / (s * 512ull);
	return TRUE;
}
EXPORT WINBOOL WINAPI GetDiskFreeSpaceA(LPCSTR root, LPDWORD spc, LPDWORD bps, LPDWORD freec, LPDWORD totalc) { WTMP(w, root); return GetDiskFreeSpaceW(w.s, spc, bps, freec, totalc); }

EXPORT WINBOOL WINAPI GetVolumePathNameW(LPCWSTR s, LPWSTR out, DWORD max)
{
	WCHAR r[4];
	if (!root_of(s, r)) return FALSE;
	return give(r, 3, out, max) == 3 ? TRUE : fail(ERROR_FILENAME_EXCED_RANGE);
}
EXPORT WINBOOL WINAPI GetVolumePathNameA(LPCSTR s, LPSTR out, DWORD max) { WTMP(w, s); WCHAR r[4]; if (!root_of(w.s, r)) return FALSE; return to_ansi(r, 3, out, max) == 3 ? TRUE : fail(ERROR_FILENAME_EXCED_RANGE); }

/* a volume is named after its drive letter */
static const WCHAR volname[] = L"\\\\?\\Volume{00000000-0000-0000-0000-0000000000";
EXPORT WINBOOL WINAPI GetVolumeNameForVolumeMountPointW(LPCWSTR s, LPWSTR out, DWORD max)
{
	WCHAR r[4], v[60];
	if (!root_of(s, r)) return FALSE;
	wcscpy(v, volname);
	SIZE_T n = wcslen(v);
	v[n++] = "0123456789abcdef"[r[0] >> 4]; v[n++] = "0123456789abcdef"[r[0] & 15]; v[n++] = '}'; v[n++] = '\\'; v[n] = 0;
	return give(v, n, out, max) == n ? TRUE : fail(ERROR_FILENAME_EXCED_RANGE);
}
EXPORT WINBOOL WINAPI GetVolumeNameForVolumeMountPointA(LPCSTR s, LPSTR out, DWORD max) { WTMP(w, s); WCHAR v[60]; return GetVolumeNameForVolumeMountPointW(w.s, v, 60) && to_ansi(v, wcslen(v), out, max) < max; }
static WCHAR letter_of(const WCHAR *v)
{
	SIZE_T n = COUNT(volname) - 1;
	if (_wcsnicmp(v, volname, n)) return 0;
	int c = 0;
	for (int i = 0; i < 2; i++) { WCHAR x = v[n + i]; c = c * 16 + (x <= '9' ? x - '0' : (x | 32) - 'a' + 10); }
	return c;
}
EXPORT WINBOOL WINAPI GetVolumePathNamesForVolumeNameW(LPCWSTR v, LPWCH out, DWORD max, PDWORD n)
{
	WCHAR c = letter_of(v);
	if (!c) return fail(ERROR_FILE_NOT_FOUND);
	if (n) *n = 5;
	if (max < 5) return fail(ERROR_MORE_DATA);
	out[0] = c; out[1] = ':'; out[2] = '\\'; out[3] = out[4] = 0;
	return TRUE;
}
EXPORT WINBOOL WINAPI GetVolumePathNamesForVolumeNameA(LPCSTR v, LPCH out, DWORD max, PDWORD n) { WTMP(w, v); WCHAR t[8]; if (!GetVolumePathNamesForVolumeNameW(w.s, t, 8, n)) return FALSE; if (max < 5) return fail(ERROR_MORE_DATA); for (int i = 0; i < 5; i++) out[i] = t[i]; return TRUE; }
static BOOL next_volume(ULONG_PTR *at, WCHAR *out, DWORD max)
{
	DWORD m = GetLogicalDrives();
	WCHAR r[] = L"A:\\";
	while (*at < 26 && !(m >> *at & 1)) (*at)++;
	if (*at >= 26) return fail(ERROR_NO_MORE_FILES);
	r[0] = 'A' + (*at)++;
	return GetVolumeNameForVolumeMountPointW(r, out, max);
}
EXPORT HANDLE WINAPI FindFirstVolumeW(LPWSTR out, DWORD max) { ULONG_PTR *p = mem_get(8); if (next_volume(p, out, max)) return p; mem_put(p); return INVALID_HANDLE_VALUE; }
EXPORT WINBOOL WINAPI FindNextVolumeW(HANDLE h, LPWSTR out, DWORD max) { return next_volume(h, out, max); }
EXPORT WINBOOL WINAPI FindVolumeClose(HANDLE h) { mem_put(h); return TRUE; }
EXPORT HANDLE WINAPI FindFirstVolumeA(LPSTR out, DWORD max) { WCHAR w[60]; HANDLE h = FindFirstVolumeW(w, 60); if (h != INVALID_HANDLE_VALUE) to_ansi(w, wcslen(w), out, max); return h; }
EXPORT WINBOOL WINAPI FindNextVolumeA(HANDLE h, LPSTR out, DWORD max) { WCHAR w[60]; if (!FindNextVolumeW(h, w, 60)) return FALSE; to_ansi(w, wcslen(w), out, max); return TRUE; }
EXPORT DWORD WINAPI QueryDosDeviceW(LPCWSTR name, LPWSTR out, DWORD max)
{
	WCHAR t[] = L"\\Device\\HarddiskVolume1\0";
	if (!name || name[1] != ':') { set_error(ERROR_FILE_NOT_FOUND); return 0; }
	t[22] = '1' + ((name[0] | 32) == 'z');
	if (max < COUNT(t)) { set_error(ERROR_INSUFFICIENT_BUFFER); return 0; }
	memcpy(out, t, sizeof t);
	return COUNT(t);
}
EXPORT WINBOOL WINAPI DefineDosDeviceW(DWORD f, LPCWSTR n, LPCWSTR t) { (void)f; (void)n; (void)t; return fail(ERROR_ACCESS_DENIED); }
