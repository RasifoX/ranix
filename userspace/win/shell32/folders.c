/* SPDX-License-Identifier: EUPL-1.2 */
/* folders.c: where things are kept, and lists of items */
#include "shell.h"

#define USER L"%USERPROFILE%"
static const struct { int csidl; GUID id; const WCHAR *path; } dirs[] = {
	{ CSIDL_DESKTOPDIRECTORY, { 0xb4bfcc3a, 0xdb2c, 0x424c, { 0xb0, 0x29, 0x7f, 0xe9, 0x9a, 0x87, 0xc6, 0x41 } }, USER L"\\Desktop" },
	{ CSIDL_PERSONAL, { 0xfdd39ad0, 0x238f, 0x46af, { 0xad, 0xb4, 0x6c, 0x85, 0x48, 0x03, 0x69, 0xc7 } }, USER L"\\Documents" },
	{ CSIDL_MYMUSIC, { 0x4bd8d571, 0x6d19, 0x48d3, { 0xbe, 0x97, 0x42, 0x22, 0x20, 0x08, 0x0e, 0x43 } }, USER L"\\Music" },
	{ CSIDL_MYPICTURES, { 0x33e28130, 0x4e1e, 0x4676, { 0x83, 0x5a, 0x98, 0x39, 0x5c, 0x3b, 0xc3, 0xbb } }, USER L"\\Pictures" },
	{ CSIDL_MYVIDEO, { 0x18989b1d, 0x99b5, 0x455b, { 0x84, 0x1c, 0xab, 0x7c, 0x74, 0xe4, 0xdd, 0xfc } }, USER L"\\Videos" },
	{ -1, { 0x374de290, 0x123f, 0x4565, { 0x91, 0x64, 0x39, 0xc4, 0x92, 0x5e, 0x46, 0x7b } }, USER L"\\Downloads" },
	{ -1, { 0x4c5c32ff, 0xbb9d, 0x43b0, { 0xb5, 0xb4, 0x2d, 0x72, 0xe5, 0x4e, 0xaa, 0xa4 } }, USER L"\\Saved Games" },
	{ -1, { 0xb7bede81, 0xdf94, 0x4682, { 0xa7, 0xd8, 0x57, 0xa5, 0x26, 0x20, 0xb8, 0x6f } }, USER L"\\Pictures\\Screenshots" },
	{ -1, { 0x56784854, 0xc6cb, 0x462b, { 0x81, 0x69, 0x88, 0xe3, 0x50, 0xac, 0xb8, 0x82 } }, USER L"\\Contacts" },
	{ -1, { 0xbfb9d5e0, 0xc6a9, 0x404c, { 0xb2, 0xb2, 0xae, 0x6d, 0xb6, 0xaf, 0x49, 0x68 } }, USER L"\\Links" },
	{ -1, { 0x7d1d3a04, 0xdebb, 0x4115, { 0x95, 0xcf, 0x2f, 0x29, 0xda, 0x29, 0x20, 0xda } }, USER L"\\Searches" },
	{ CSIDL_FAVORITES, { 0x1777f761, 0x68ad, 0x4d8a, { 0x87, 0xbd, 0x30, 0xb7, 0x59, 0xfa, 0x33, 0xdd } }, USER L"\\Favorites" },
	{ CSIDL_PROFILE, { 0x5e6c858f, 0x0e22, 0x4760, { 0x9a, 0xfe, 0xea, 0x33, 0x17, 0xb6, 0x71, 0x73 } }, USER },
	{ CSIDL_APPDATA, { 0x3eb685db, 0x65f9, 0x4cf6, { 0xa0, 0x3a, 0xe3, 0xef, 0x65, 0x72, 0x9f, 0x3d } }, L"%APPDATA%" },
	{ CSIDL_LOCAL_APPDATA, { 0xf1b32785, 0x6fba, 0x4fcf, { 0x9d, 0x55, 0x7b, 0x8e, 0x7f, 0x15, 0x70, 0x91 } }, L"%LOCALAPPDATA%" },
	{ -1, { 0xa520a1a4, 0x1780, 0x4ff6, { 0xbd, 0x18, 0x16, 0x73, 0x43, 0xc5, 0xaf, 0x16 } }, USER L"\\AppData\\LocalLow" },
	{ -1, { 0x5cd7aee2, 0x2219, 0x4a67, { 0xb8, 0x5d, 0x6c, 0x9c, 0xe1, 0x56, 0x60, 0xcb } }, L"%LOCALAPPDATA%\\Programs" },
	{ CSIDL_TEMPLATES, { 0xa63293e8, 0x664e, 0x48db, { 0xa0, 0x79, 0xdf, 0x75, 0x9e, 0x05, 0x09, 0xf7 } }, L"%APPDATA%\\Microsoft\\Windows\\Templates" },
	{ CSIDL_RECENT, { 0xae50c081, 0xebd2, 0x438a, { 0x86, 0x55, 0x8a, 0x09, 0x2e, 0x34, 0x98, 0x7a } }, L"%APPDATA%\\Microsoft\\Windows\\Recent" },
	{ CSIDL_SENDTO, { 0x8983036c, 0x27c0, 0x404b, { 0x8f, 0x08, 0x10, 0x2d, 0x10, 0xdc, 0xfd, 0x74 } }, L"%APPDATA%\\Microsoft\\Windows\\SendTo" },
	{ CSIDL_STARTMENU, { 0x625b53c3, 0xab48, 0x4ec1, { 0xba, 0x1f, 0xa1, 0xef, 0x41, 0x46, 0xfc, 0x19 } }, L"%APPDATA%\\Microsoft\\Windows\\Start Menu" },
	{ CSIDL_PROGRAMS, { 0xa77f5d77, 0x2e2b, 0x44c3, { 0xa6, 0xa2, 0xab, 0xa6, 0x01, 0x05, 0x4a, 0x51 } }, L"%APPDATA%\\Microsoft\\Windows\\Start Menu\\Programs" },
	{ CSIDL_STARTUP, { 0xb97d20bb, 0xf46a, 0x4c97, { 0xba, 0x10, 0x5e, 0x36, 0x08, 0x43, 0x08, 0x54 } }, L"%APPDATA%\\Microsoft\\Windows\\Start Menu\\Programs\\Startup" },
	{ CSIDL_ADMINTOOLS, { 0x724ef170, 0xa42d, 0x4fef, { 0x9f, 0x26, 0xb6, 0x0e, 0x84, 0x6f, 0xba, 0x4f } }, L"%APPDATA%\\Microsoft\\Windows\\Start Menu\\Programs\\Administrative Tools" },
	{ CSIDL_INTERNET_CACHE, { 0x352481e8, 0x33be, 0x4251, { 0xba, 0x85, 0x60, 0x07, 0xca, 0xed, 0xcf, 0x9d } }, L"%LOCALAPPDATA%\\Microsoft\\Windows\\INetCache" },
	{ CSIDL_COOKIES, { 0x2b0f765d, 0xc0e9, 0x4171, { 0x90, 0x8e, 0x08, 0xa6, 0x11, 0xb8, 0x4f, 0xf6 } }, L"%LOCALAPPDATA%\\Microsoft\\Windows\\INetCookies" },
	{ CSIDL_HISTORY, { 0xd9dc8a3b, 0xb784, 0x432e, { 0xa7, 0x81, 0x5a, 0x11, 0x30, 0xa7, 0x59, 0x63 } }, L"%LOCALAPPDATA%\\Microsoft\\Windows\\History" },
	{ CSIDL_COMMON_APPDATA, { 0x62ab5d82, 0xfdc1, 0x4dc3, { 0xa9, 0xdd, 0x07, 0x0d, 0x1d, 0x49, 0x5d, 0x97 } }, L"%ALLUSERSPROFILE%" },
	{ CSIDL_COMMON_DESKTOPDIRECTORY, { 0xc4aa340d, 0xf20f, 0x4863, { 0xaf, 0xef, 0xf8, 0x7e, 0xf2, 0xe6, 0xba, 0x25 } }, L"%SystemDrive%\\Users\\Public\\Desktop" },
	{ CSIDL_COMMON_DOCUMENTS, { 0xed4824af, 0xdce4, 0x45a8, { 0x81, 0xe2, 0xfc, 0x79, 0x65, 0x08, 0x36, 0x34 } }, L"%SystemDrive%\\Users\\Public\\Documents" },
	{ CSIDL_COMMON_MUSIC, { 0x3214fab5, 0x9757, 0x4298, { 0xbb, 0x61, 0x92, 0xa9, 0xde, 0xaa, 0x44, 0xff } }, L"%SystemDrive%\\Users\\Public\\Music" },
	{ CSIDL_COMMON_PICTURES, { 0xb6ebfb86, 0x6907, 0x413c, { 0x9a, 0xf7, 0x4f, 0xc2, 0xab, 0xf0, 0x7c, 0xc5 } }, L"%SystemDrive%\\Users\\Public\\Pictures" },
	{ CSIDL_COMMON_VIDEO, { 0x2400183a, 0x6185, 0x49fb, { 0xa2, 0xd8, 0x4a, 0x39, 0x2a, 0x60, 0x2b, 0xa3 } }, L"%SystemDrive%\\Users\\Public\\Videos" },
	{ -1, { 0xdfdf76a2, 0xc82a, 0x4d63, { 0x90, 0x6a, 0x56, 0x44, 0xac, 0x45, 0x73, 0x85 } }, L"%SystemDrive%\\Users\\Public" },
	{ -1, { 0x0762d272, 0xc50a, 0x4bb0, { 0xa3, 0x82, 0x69, 0x7d, 0xcd, 0x72, 0x9b, 0x80 } }, L"%SystemDrive%\\Users" },
	{ CSIDL_COMMON_STARTMENU, { 0xa4115719, 0xd62e, 0x491d, { 0xaa, 0x7c, 0xe7, 0x4b, 0x8b, 0xe3, 0xb0, 0x67 } }, L"%ALLUSERSPROFILE%\\Microsoft\\Windows\\Start Menu" },
	{ CSIDL_COMMON_PROGRAMS, { 0x0139d44e, 0x6afe, 0x49f2, { 0x86, 0x90, 0x3d, 0xaf, 0xca, 0xe6, 0xff, 0xb8 } }, L"%ALLUSERSPROFILE%\\Microsoft\\Windows\\Start Menu\\Programs" },
	{ CSIDL_COMMON_STARTUP, { 0x82a5ea35, 0xd9cd, 0x47c5, { 0x96, 0x29, 0xe1, 0x5d, 0x2f, 0x71, 0x4e, 0x6e } }, L"%ALLUSERSPROFILE%\\Microsoft\\Windows\\Start Menu\\Programs\\StartUp" },
	{ CSIDL_COMMON_TEMPLATES, { 0xb94237e7, 0x57ac, 0x4347, { 0x91, 0x51, 0xb0, 0x8c, 0x6c, 0x32, 0xd1, 0xf7 } }, L"%ALLUSERSPROFILE%\\Microsoft\\Windows\\Templates" },
	{ CSIDL_WINDOWS, { 0xf38bf404, 0x1d43, 0x42f2, { 0x93, 0x05, 0x67, 0xde, 0x0b, 0x28, 0xfc, 0x23 } }, L"%SystemRoot%" },
	{ CSIDL_SYSTEM, { 0x1ac14e77, 0x02e7, 0x4e5d, { 0xb7, 0x44, 0x2e, 0xb1, 0xae, 0x51, 0x98, 0xb7 } }, L"%SystemRoot%\\system32" },
	{ CSIDL_SYSTEMX86, { 0xd65231b0, 0xb2f1, 0x4857, { 0xa4, 0xce, 0xa8, 0xe7, 0xc6, 0xea, 0x7d, 0x27 } }, L"%SystemRoot%\\SysWOW64" },
	{ CSIDL_FONTS, { 0xfd228cb7, 0xae11, 0x4ae3, { 0x86, 0x4c, 0x16, 0xf3, 0x91, 0x0a, 0xb8, 0xfe } }, L"%SystemRoot%\\Fonts" },
	{ CSIDL_RESOURCES, { 0x8ad10c31, 0x2adb, 0x4296, { 0xa8, 0xf7, 0xe4, 0x70, 0x12, 0x32, 0xc9, 0x72 } }, L"%SystemRoot%\\resources" },
	{ CSIDL_PROGRAM_FILES, { 0x905e63b6, 0xc1bf, 0x494e, { 0xb2, 0x9c, 0x65, 0xb7, 0x32, 0xd3, 0xd2, 0x1a } }, L"%ProgramFiles%" },
	{ -1, { 0x6d809377, 0x6af0, 0x444b, { 0x89, 0x57, 0xa3, 0x77, 0x3f, 0x02, 0x20, 0x0e } }, L"%ProgramFiles%" },
	{ CSIDL_PROGRAM_FILESX86, { 0x7c5a40ef, 0xa0fb, 0x4bfc, { 0x87, 0x4a, 0xc0, 0xf2, 0xe0, 0xb9, 0xfa, 0x8e } }, L"%SystemDrive%\\Program Files (x86)" },
	{ CSIDL_PROGRAM_FILES_COMMON, { 0xf7f1ed05, 0x9f6d, 0x47a2, { 0xaa, 0xae, 0x29, 0xd3, 0x17, 0xc6, 0xf0, 0x66 } }, L"%CommonProgramFiles%" },
	{ CSIDL_PROGRAM_FILES_COMMONX86, { 0xde974d24, 0xd9c6, 0x4d3e, { 0xbf, 0x91, 0xf4, 0x45, 0x51, 0x20, 0xb9, 0x17 } }, L"%SystemDrive%\\Program Files (x86)\\Common Files" },
};

BOOL make_dirs(const WCHAR *path)
{
	WCHAR p[MAX_PATH];
	DWORD a = GetFileAttributesW(path);
	if (a != INVALID_FILE_ATTRIBUTES) return (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
	wcs_copy(p, path, COUNT(p));
	for (WCHAR *s = p + 3; s - p < COUNT(p) && *s; s++) if (*s == '\\' || *s == '/') { WCHAR c = *s; *s = 0; CreateDirectoryW(p, NULL); *s = c; }
	return CreateDirectoryW(p, NULL) || GetLastError() == ERROR_ALREADY_EXISTS;
}
static BOOL expand(const WCHAR *s, WCHAR *out)
{
	if (!wcschr(s, '%')) { wcs_copy(out, s, MAX_PATH); return TRUE; }
	DWORD n = ExpandEnvironmentStringsW(s, out, MAX_PATH);
	return n && n <= MAX_PATH && *out != '%';
}
HRESULT folder_path(int c, BOOL dflt, WCHAR *out)
{
	UNUSED(dflt);
	c &= 0xff;
	if (c == CSIDL_DESKTOP) c = CSIDL_DESKTOPDIRECTORY;
	if (c == CSIDL_MYDOCUMENTS) c = CSIDL_PERSONAL;
	if (c == CSIDL_ALTSTARTUP) c = CSIDL_STARTUP;
	for (int i = 0; i < COUNT(dirs); i++) if (dirs[i].csidl == c) return expand(dirs[i].path, out) ? S_OK : E_FAIL;
	*out = 0;
	return c == CSIDL_DRIVES || c == CSIDL_NETWORK || c == CSIDL_BITBUCKET || c == CSIDL_PRINTERS || c == CSIDL_CONTROLS || c == CSIDL_INTERNET || c == CSIDL_CONNECTIONS ? E_FAIL : E_INVALIDARG;
}

EXPORT HRESULT WINAPI SHGetFolderPathW(HWND w, int c, HANDLE t, DWORD f, LPWSTR out)
{
	WCHAR p[MAX_PATH];
	UNUSED(w); UNUSED(t);
	if (!out) return E_INVALIDARG;
	*out = 0;
	HRESULT r = folder_path(c, f == SHGFP_TYPE_DEFAULT, p);
	if (FAILED(r)) return r;
	if (c & CSIDL_FLAG_CREATE) { if (!make_dirs(p)) return HRESULT_FROM_WIN32(GetLastError()); }
	else if (!(c & CSIDL_FLAG_DONT_VERIFY) && GetFileAttributesW(p) == INVALID_FILE_ATTRIBUTES) {
		/* folders Windows makes with the account are there as soon as somebody asks */
		if (!make_dirs(p)) return S_FALSE;
	}
	wcscpy(out, p);
	return S_OK;
}
EXPORT HRESULT WINAPI SHGetFolderPathA(HWND w, int c, HANDLE t, DWORD f, LPSTR out) { WCHAR p[MAX_PATH]; if (!out) return E_INVALIDARG; HRESULT r = SHGetFolderPathW(w, c, t, f, p); if (r == S_OK) to_ansi(p, out, MAX_PATH); else *out = 0; return r; }
EXPORT HRESULT WINAPI SHGetFolderPathAndSubDirW(HWND w, int c, HANDLE t, DWORD f, LPCWSTR sub, LPWSTR out)
{
	WCHAR p[MAX_PATH];
	if (!out) return E_INVALIDARG;
	HRESULT r = SHGetFolderPathW(w, c, t, f, p);
	*out = 0;
	if (r != S_OK) return r;
	if (sub && *sub) { SIZE_T n = wcslen(p); if (n + wcslen(sub) + 2 > MAX_PATH) return HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE); p[n] = '\\'; wcscpy(p + n + 1, sub); if (c & CSIDL_FLAG_CREATE ? !make_dirs(p) : GetFileAttributesW(p) == INVALID_FILE_ATTRIBUTES) return HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND); }
	wcscpy(out, p);
	return S_OK;
}
EXPORT HRESULT WINAPI SHGetFolderPathAndSubDirA(HWND w, int c, HANDLE t, DWORD f, LPCSTR sub, LPSTR out) { WCHAR p[MAX_PATH]; AUTOFREE WCHAR *s = sub ? wide_of(CP_ACP, sub, -1) : NULL; HRESULT r = SHGetFolderPathAndSubDirW(w, c, t, f, s, p); if (r == S_OK) to_ansi(p, out, MAX_PATH); return r; }
EXPORT WINBOOL WINAPI SHGetSpecialFolderPathW(HWND w, LPWSTR out, int c, WINBOOL make) { return SHGetFolderPathW(w, c | (make ? CSIDL_FLAG_CREATE : 0), NULL, 0, out) == S_OK; }
EXPORT WINBOOL WINAPI SHGetSpecialFolderPathA(HWND w, LPSTR out, int c, WINBOOL make) { return SHGetFolderPathA(w, c | (make ? CSIDL_FLAG_CREATE : 0), NULL, 0, out) == S_OK; }

static int known(REFGUID g) { for (int i = 0; i < COUNT(dirs); i++) if (SAME(&dirs[i].id, g)) return i; return -1; }
EXPORT HRESULT WINAPI SHGetKnownFolderPath(REFKNOWNFOLDERID g, DWORD f, HANDLE t, PWSTR *o)
{
	WCHAR p[MAX_PATH];
	int i = known(g);
	UNUSED(t);
	if (!o) return E_INVALIDARG;
	*o = NULL;
	if (i < 0) return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
	if (!expand(dirs[i].path, p)) return E_FAIL;
	if (!(f & KF_FLAG_DONT_VERIFY) && GetFileAttributesW(p) == INVALID_FILE_ATTRIBUTES && !make_dirs(p)) return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
	*o = CoTaskMemAlloc((wcslen(p) + 1) * 2);
	if (!*o) return E_OUTOFMEMORY;
	wcscpy(*o, p);
	return S_OK;
}
EXPORT HRESULT WINAPI SHSetKnownFolderPath(REFKNOWNFOLDERID g, DWORD f, HANDLE t, PCWSTR p) { UNUSED(g); UNUSED(f); UNUSED(t); UNUSED(p); return E_ACCESSDENIED; }
EXPORT HRESULT WINAPI SHGetKnownFolderIDList(REFKNOWNFOLDERID g, DWORD f, HANDLE t, PIDLIST_ABSOLUTE *o) { PWSTR p; if (!o) return E_INVALIDARG; *o = NULL; HRESULT r = SHGetKnownFolderPath(g, f, t, &p); if (FAILED(r)) return r; *o = idl_of(p); CoTaskMemFree(p); return *o ? S_OK : E_OUTOFMEMORY; }
EXPORT HRESULT WINAPI SHGetKnownFolderItem(REFKNOWNFOLDERID g, KNOWN_FOLDER_FLAG f, HANDLE t, REFIID i, void **o) { PWSTR p; if (!o) return E_INVALIDARG; *o = NULL; HRESULT r = SHGetKnownFolderPath(g, f, t, &p); if (FAILED(r)) return r; r = item_new(p, i, o); CoTaskMemFree(p); return r; }
EXPORT HRESULT WINAPI SHGetFolderLocation(HWND w, int c, HANDLE t, DWORD f, LPITEMIDLIST *o)
{
	WCHAR p[MAX_PATH] = { 0 };
	if (!o) return E_INVALIDARG;
	*o = NULL;
	if ((c & 0xff) != CSIDL_DESKTOP && (c & 0xff) != CSIDL_DRIVES) { HRESULT r = SHGetFolderPathW(w, c, t, f, p); if (r != S_OK) return FAILED(r) ? r : E_FAIL; }
	*o = idl_of(p);
	return *o ? S_OK : E_OUTOFMEMORY;
}
EXPORT HRESULT WINAPI SHGetSpecialFolderLocation(HWND w, int c, LPITEMIDLIST *o) { return SHGetFolderLocation(w, c, NULL, 0, o); }

/* number 89: the item list itself, 0 when there is none */
EXPORT LPITEMIDLIST WINAPI SHCloneSpecialIDList(HWND w, int c, BOOL make) { LPITEMIDLIST l; return SHGetFolderLocation(w, (c & 0xff) | (make ? CSIDL_FLAG_CREATE : 0), NULL, 0, &l) == S_OK ? l : NULL; }

EXPORT int WINAPI SHCreateDirectoryExW(HWND w, LPCWSTR p, const SECURITY_ATTRIBUTES *s)
{
	UNUSED(w);
	if (!p || !*p) return ERROR_BAD_PATHNAME;
	if (p[0] != '\\' && p[1] != ':') return ERROR_BAD_PATHNAME;
	if (GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES) return ERROR_ALREADY_EXISTS;
	WCHAR up[MAX_PATH];
	wcs_copy(up, p, COUNT(up));
	SIZE_T n = wcslen(up);
	while (n && (up[n - 1] == '\\' || up[n - 1] == '/')) up[--n] = 0;
	WCHAR *k = wcsrchr(up, '\\');
	if (k && k - up > 2) { *k = 0; if (!make_dirs(up)) return (int)GetLastError(); }
	return CreateDirectoryW(p, (LPSECURITY_ATTRIBUTES)s) ? ERROR_SUCCESS : (int)GetLastError();
}
EXPORT int WINAPI SHCreateDirectoryExA(HWND w, LPCSTR p, const SECURITY_ATTRIBUTES *s) { AUTOFREE WCHAR *q = p ? wide_of(CP_ACP, p, -1) : NULL; return SHCreateDirectoryExW(w, q, s); }
EXPORT int WINAPI SHCreateDirectory(HWND w, LPCWSTR p) { return SHCreateDirectoryExW(w, p, NULL); }

/* ---- item lists: "RX" and the path in one item --------------------------------------------------------------------------------- */

static UINT idl_size(LPCITEMIDLIST l) { UINT n = 2; if (!l) return 0; for (const SHITEMID *i = &l->mkid; i->cb; i = (const SHITEMID *)((const BYTE *)i + i->cb)) n += i->cb; return n; }
LPITEMIDLIST idl_of(const WCHAR *p)
{
	SIZE_T n = *p ? (wcslen(p) + 1) * 2 + 4 : 0;
	BYTE *b = CoTaskMemAlloc(n + 2);
	if (!b) return NULL;
	memset(b, 0, n + 2);
	if (n) { *(USHORT *)b = (USHORT)n; b[2] = 'R'; b[3] = 'X'; memcpy(b + 4, p, n - 4); }
	return (LPITEMIDLIST)b;
}
BOOL idl_path(LPCITEMIDLIST l, WCHAR *out, int n)
{
	const BYTE *b = (const BYTE *)l, *last = NULL;
	if (n) *out = 0;
	if (!l) return FALSE;
	for (; *(const USHORT *)b; b += *(const USHORT *)b) last = b;
	if (!last) { WCHAR p[MAX_PATH]; if (FAILED(folder_path(CSIDL_DESKTOPDIRECTORY, FALSE, p))) return FALSE; wcs_copy(out, p, (SIZE_T)n); return TRUE; }
	if (last[2] != 'R' || last[3] != 'X') return FALSE;
	const WCHAR *w = (const WCHAR *)(last + 4);
	/* an item below another may have only its name */
	if (w[0] && w[1] != ':' && w[0] != '\\' && last != (const BYTE *)l) { wcs_copy(out, (const WCHAR *)((const BYTE *)l + 4), (SIZE_T)n); SIZE_T k = wcslen(out); if (k + wcslen(w) + 2 < (SIZE_T)n) { if (k && out[k - 1] != '\\') out[k++] = '\\'; wcscpy(out + k, w); } return TRUE; }
	wcs_copy(out, w, (SIZE_T)n);
	return TRUE;
}
EXPORT WINBOOL WINAPI SHGetPathFromIDListW(LPCITEMIDLIST l, LPWSTR out) { return idl_path(l, out, MAX_PATH); }
EXPORT WINBOOL WINAPI SHGetPathFromIDListA(LPCITEMIDLIST l, LPSTR out) { WCHAR p[MAX_PATH]; if (!idl_path(l, p, MAX_PATH)) { *out = 0; return FALSE; } to_ansi(p, out, MAX_PATH); return TRUE; }
EXPORT WINBOOL WINAPI SHGetPathFromIDListEx(LPCITEMIDLIST l, LPWSTR out, DWORD n, GPFIDL_FLAGS f) { UNUSED(f); return idl_path(l, out, (int)n); }
EXPORT LPITEMIDLIST WINAPI ILCreateFromPathW(LPCWSTR p) { WCHAR f[MAX_PATH]; if (!p || !GetFullPathNameW(p, MAX_PATH, f, NULL)) return NULL; return idl_of(f); }
EXPORT LPITEMIDLIST WINAPI ILCreateFromPathA(LPCSTR p) { AUTOFREE WCHAR *w = p ? wide_of(CP_ACP, p, -1) : NULL; return ILCreateFromPathW(w); }
EXPORT LPITEMIDLIST WINAPI SHSimpleIDListFromPath(LPCWSTR p) { return ILCreateFromPathW(p); }
EXPORT void WINAPI ILFree(LPITEMIDLIST l) { CoTaskMemFree(l); }
EXPORT UINT WINAPI ILGetSize(LPCITEMIDLIST l) { return idl_size(l); }
EXPORT LPITEMIDLIST WINAPI ILClone(LPCITEMIDLIST l) { UINT n = idl_size(l); void *p = n ? CoTaskMemAlloc(n) : NULL; if (p) memcpy(p, l, n); return p; }
EXPORT LPITEMIDLIST WINAPI ILCloneFirst(LPCITEMIDLIST l) { UINT n = l ? l->mkid.cb : 0; BYTE *p = l ? CoTaskMemAlloc(n + 2u) : NULL; if (p) { memcpy(p, l, n); p[n] = p[n + 1] = 0; } return (LPITEMIDLIST)p; }
EXPORT LPITEMIDLIST WINAPI ILCombine(LPCITEMIDLIST a, LPCITEMIDLIST b) { UINT n = a ? idl_size(a) - 2 : 0, m = b ? idl_size(b) : 2; BYTE *p = CoTaskMemAlloc(n + m); if (!p) return NULL; if (n) memcpy(p, a, n); if (b) memcpy(p + n, b, m); else p[n] = p[n + 1] = 0; return (LPITEMIDLIST)p; }
EXPORT LPITEMIDLIST WINAPI ILGetNext(LPCITEMIDLIST l) { return !l || !l->mkid.cb ? NULL : (LPITEMIDLIST)((BYTE *)l + l->mkid.cb); }
EXPORT LPITEMIDLIST WINAPI ILFindLastID(LPCITEMIDLIST l) { LPCITEMIDLIST k = l; if (!l) return NULL; while (l->mkid.cb) { k = l; l = (LPCITEMIDLIST)((const BYTE *)l + l->mkid.cb); } return (LPITEMIDLIST)k; }
EXPORT WINBOOL WINAPI ILRemoveLastID(LPITEMIDLIST l) { if (!l || !l->mkid.cb) return FALSE; ILFindLastID(l)->mkid.cb = 0; return TRUE; }
EXPORT WINBOOL WINAPI ILIsEqual(LPCITEMIDLIST a, LPCITEMIDLIST b) { WCHAR p[MAX_PATH], q[MAX_PATH]; return idl_path(a, p, MAX_PATH) && idl_path(b, q, MAX_PATH) && !_wcsicmp(p, q); }
EXPORT WINBOOL WINAPI ILIsParent(LPCITEMIDLIST a, LPCITEMIDLIST b, WINBOOL direct) { WCHAR p[MAX_PATH], q[MAX_PATH]; if (!idl_path(a, p, MAX_PATH) || !idl_path(b, q, MAX_PATH)) return FALSE; SIZE_T n = wcslen(p); return !_wcsnicmp(p, q, n) && q[n] == '\\' && (!direct || !wcschr(q + n + 1, '\\')); }
EXPORT LPITEMIDLIST WINAPI ILAppendID(LPITEMIDLIST l, LPCSHITEMID i, WINBOOL end) { UNUSED(end); BYTE *t = mem_get(i->cb + 2u); if (!t) return NULL; memcpy(t, i, i->cb); LPITEMIDLIST r = ILCombine(l, (LPCITEMIDLIST)t); mem_put(t); ILFree(l); return r; }
EXPORT HRESULT WINAPI SHParseDisplayName(LPCWSTR n, IBindCtx *b, LPITEMIDLIST *o, SFGAOF in, SFGAOF *out)
{
	WCHAR p[MAX_PATH];
	UNUSED(b);
	if (!n || !o) return E_INVALIDARG;
	*o = NULL;
	if (!GetFullPathNameW(n, MAX_PATH, p, NULL)) return E_INVALIDARG;
	DWORD a = GetFileAttributesW(p);
	if (a == INVALID_FILE_ATTRIBUTES) return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
	if (out) *out = in & (SFGAO_FILESYSTEM | (a & FILE_ATTRIBUTE_DIRECTORY ? SFGAO_FOLDER | SFGAO_FILESYSANCESTOR : SFGAO_STREAM));
	*o = idl_of(p);
	return *o ? S_OK : E_OUTOFMEMORY;
}
EXPORT HRESULT WINAPI SHILCreateFromPath(LPCWSTR p, LPITEMIDLIST *o, DWORD *a) { UNUSED(a); return SHParseDisplayName(p, NULL, o, 0, NULL); }
EXPORT HRESULT WINAPI SHGetNameFromIDList(LPCITEMIDLIST l, SIGDN s, PWSTR *o)
{
	WCHAR p[MAX_PATH];
	if (!o) return E_INVALIDARG;
	*o = NULL;
	if (!idl_path(l, p, MAX_PATH)) return E_INVALIDARG;
	const WCHAR *k = wcsrchr(p, '\\');
	const WCHAR *r = s == SIGDN_FILESYSPATH || s == SIGDN_DESKTOPABSOLUTEPARSING || s == SIGDN_DESKTOPABSOLUTEEDITING || !k || !k[1] ? p : k + 1;
	*o = CoTaskMemAlloc((wcslen(r) + 1) * 2);
	if (!*o) return E_OUTOFMEMORY;
	wcscpy(*o, r);
	return S_OK;
}
