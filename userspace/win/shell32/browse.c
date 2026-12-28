/* SPDX-License-Identifier: EUPL-1.2 */
/* browse.c: SHBrowseForFolder, a dialog with a list of folders to walk through */
#include "shell.h"

enum { ID_TITLE = 100, ID_PATH, ID_LIST, ID_NEW, ID_STATUS };
struct state { LPBROWSEINFOW b; WCHAR cur[MAX_PATH], root[MAX_PATH], sel[MAX_PATH]; BOOL ok; };

static int tell(HWND w, const struct state *s, UINT m, LPARAM l) { return s->b->lpfn ? s->b->lpfn(w, m, l, s->b->lParam) : 0; }
static void chosen(HWND w, struct state *s, const WCHAR *p)
{
	wcs_copy(s->sel, p, MAX_PATH);
	SetDlgItemTextW(w, ID_PATH, *p ? p : L"This PC");
	EnableWindow(GetDlgItem(w, IDOK), *p != 0);
	LPITEMIDLIST l = idl_of(p);
	if (l) { tell(w, s, BFFM_SELCHANGED, (LPARAM)l); CoTaskMemFree(l); }
}
static void join(WCHAR *o, const WCHAR *d, const WCHAR *n) { SIZE_T k = wcslen(d); wcscpy(o, d); if (k && o[k - 1] != '\\' && k < MAX_PATH - 1) o[k++] = '\\'; wcs_copy(o + k, n, MAX_PATH - k); }
/* the folders below cur; "" = the drives */
static void fill(HWND w, struct state *s)
{
	HWND l = GetDlgItem(w, ID_LIST);
	WCHAR p[MAX_PATH];
	SendMessageW(l, WM_SETREDRAW, FALSE, 0);
	SendMessageW(l, LB_RESETCONTENT, 0, 0);
	if (!*s->cur) {
		DWORD d = GetLogicalDrives();
		for (int i = 0; i < 26; i++) if (d & 1u << i) { WCHAR n[4] = { (WCHAR)('A' + i), ':', '\\', 0 }; SendMessageW(l, LB_ADDSTRING, 0, (LPARAM)n); }
	} else {
		WIN32_FIND_DATAW f;
		join(p, s->cur, L"*");
		HANDLE h = FindFirstFileW(p, &f);
		if (h != INVALID_HANDLE_VALUE) {
			do if (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY && wcscmp(f.cFileName, L".") && wcscmp(f.cFileName, L"..") && !(f.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN)) SendMessageW(l, LB_ADDSTRING, 0, (LPARAM)f.cFileName);
			while (FindNextFileW(h, &f));
			FindClose(h);
		}
		if (_wcsicmp(s->cur, s->root)) SendMessageW(l, LB_INSERTSTRING, 0, (LPARAM)L"..");
	}
	SendMessageW(l, WM_SETREDRAW, TRUE, 0);
	InvalidateRect(l, NULL, TRUE);
}
static void enter(HWND w, struct state *s, const WCHAR *n)
{
	WCHAR p[MAX_PATH];
	if (!wcscmp(n, L"..")) { wcscpy(p, s->cur); SIZE_T k = wcslen(p); if (k && p[k - 1] == '\\') p[--k] = 0; WCHAR *q = wcsrchr(p, '\\'); if (q) q[q - p == 2] = 0; else *p = 0; }
	else if (*s->cur) join(p, s->cur, n);
	else wcs_copy(p, n, MAX_PATH);
	wcscpy(s->cur, p);
	fill(w, s);
	chosen(w, s, s->cur);
}
static void go(HWND w, struct state *s, const WCHAR *p)
{
	DWORD a = GetFileAttributesW(p);
	WCHAR f[MAX_PATH];
	if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY) || !GetFullPathNameW(p, MAX_PATH, f, NULL)) return;
	SIZE_T n = wcslen(f);
	if (n > 3 && f[n - 1] == '\\') f[n - 1] = 0;
	wcscpy(s->cur, f);
	fill(w, s);
	chosen(w, s, s->cur);
}
static INT_PTR CALLBACK proc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
	struct state *s = (struct state *)GetWindowLongPtrW(w, DWLP_USER);
	WCHAR n[MAX_PATH];
	switch (m) {
	case WM_INITDIALOG:
		s = (struct state *)lp;
		SetWindowLongPtrW(w, DWLP_USER, lp);
		SetDlgItemTextW(w, ID_TITLE, s->b->lpszTitle ? s->b->lpszTitle : L"Choose a folder:");
		if (s->b->ulFlags & BIF_NONEWFOLDERBUTTON) ShowWindow(GetDlgItem(w, ID_NEW), SW_HIDE);
		fill(w, s);
		chosen(w, s, s->cur);
		tell(w, s, BFFM_INITIALIZED, 0);
		return TRUE;
	case WM_COMMAND:
		switch (LOWORD(wp)) {
		case ID_LIST: {
			HWND l = (HWND)lp;
			int i = (int)SendMessageW(l, LB_GETCURSEL, 0, 0);
			if (i < 0 || SendMessageW(l, LB_GETTEXTLEN, (WPARAM)i, 0) >= MAX_PATH) return TRUE;
			SendMessageW(l, LB_GETTEXT, (WPARAM)i, (LPARAM)n);
			if (HIWORD(wp) == LBN_DBLCLK) enter(w, s, n);
			else if (HIWORD(wp) == LBN_SELCHANGE && wcscmp(n, L"..")) { WCHAR p[MAX_PATH]; if (*s->cur) join(p, s->cur, n); else wcscpy(p, n); chosen(w, s, p); }
			return TRUE;
		}
		case ID_NEW: {
			WCHAR p[MAX_PATH], t[40] = L"New folder";
			if (!*s->cur) return TRUE;
			for (int i = 2; i < 1000; i++) { join(p, s->cur, t); if (CreateDirectoryW(p, NULL)) break; if (GetLastError() != ERROR_ALREADY_EXISTS) { MessageBeep(MB_ICONERROR); return TRUE; } wfmt(t, COUNT(t), L"New folder (%d)", i); }
			fill(w, s);
			SendDlgItemMessageW(w, ID_LIST, LB_SELECTSTRING, (WPARAM)-1, (LPARAM)t);
			chosen(w, s, p);
			return TRUE;
		}
		case IDOK:
			/* Enter in the list walks into the folder */
			if (GetFocus() == GetDlgItem(w, ID_LIST) && GetKeyState(VK_RETURN) < 0) { int i = (int)SendDlgItemMessageW(w, ID_LIST, LB_GETCURSEL, 0, 0); if (i >= 0 && SendDlgItemMessageW(w, ID_LIST, LB_GETTEXTLEN, (WPARAM)i, 0) < MAX_PATH) { SendDlgItemMessageW(w, ID_LIST, LB_GETTEXT, (WPARAM)i, (LPARAM)n); enter(w, s, n); return TRUE; } }
			if (!*s->sel) return TRUE;
			s->ok = TRUE;
			EndDialog(w, 1);
			return TRUE;
		case IDCANCEL: EndDialog(w, 0); return TRUE;
		}
		break;
	case BFFM_SETSELECTIONW: if (wp) go(w, s, (LPCWSTR)lp); else if (idl_path((LPCITEMIDLIST)lp, n, MAX_PATH)) go(w, s, n); return TRUE;
	case BFFM_SETSELECTIONA: if (wp) { AUTOFREE WCHAR *t = wide_of(CP_ACP, (LPCSTR)lp, -1); if (t) go(w, s, t); } else if (idl_path((LPCITEMIDLIST)lp, n, MAX_PATH)) go(w, s, n); return TRUE;
	case BFFM_ENABLEOK: EnableWindow(GetDlgItem(w, IDOK), lp != 0); return TRUE;
	case BFFM_SETSTATUSTEXTW: SetDlgItemTextW(w, ID_STATUS, (LPCWSTR)lp); return TRUE;
	case BFFM_SETSTATUSTEXTA: SetDlgItemTextA(w, ID_STATUS, (LPCSTR)lp); return TRUE;
	case BFFM_SETOKTEXT: SetDlgItemTextW(w, IDOK, (LPCWSTR)lp); return TRUE;
	}
	return FALSE;
}

/* a dialog template in memory */
static WORD *text(WORD *p, const WCHAR *s) { SIZE_T n = wcslen(s) + 1; memcpy(p, s, n * 2); return p + n; }
static WORD *control(WORD *p, DWORD style, int x, int y, int cx, int cy, WORD id, WORD cls, const WCHAR *s)
{
	p = (WORD *)(((ULONG_PTR)p + 3) & ~3ull);
	DLGITEMTEMPLATE t = { style | WS_CHILD | WS_VISIBLE, 0, (short)x, (short)y, (short)cx, (short)cy, id };
	memcpy(p, &t, sizeof t);
	p += sizeof t / 2;
	*p++ = 0xffff;
	*p++ = cls;
	p = text(p, s);
	*p++ = 0;
	return p;
}
EXPORT LPITEMIDLIST WINAPI SHBrowseForFolderW(LPBROWSEINFOW b)
{
	DWORD t[400] = { 0 };
	struct state s = { .b = b };
	if (!b) return NULL;
	if (b->pidlRoot && b->pidlRoot->mkid.cb) idl_path(b->pidlRoot, s.root, MAX_PATH);
	wcscpy(s.cur, s.root);
	if (!*s.cur) folder_path(CSIDL_PROFILE, FALSE, s.cur);
	DLGTEMPLATE d = { DS_SETFONT | DS_MODALFRAME | DS_CENTER | DS_FIXEDSYS | WS_POPUP | WS_CAPTION | WS_SYSMENU, 0, 9, 0, 0, 230, 232 };
	WORD *p = (WORD *)((BYTE *)t + 18);
	memcpy(t, &d, 18);
	*p++ = 0; *p++ = 0;
	p = text(p, L"Browse For Folder");
	*p++ = 8;
	p = text(p, L"MS Shell Dlg");
	p = control(p, SS_LEFT | SS_NOPREFIX, 7, 7, 216, 18, ID_TITLE, 0x82, L"");
	p = control(p, SS_LEFT | SS_NOPREFIX, 7, 27, 216, 9, ID_STATUS, 0x82, L"");
	p = control(p, SS_LEFT | SS_NOPREFIX | SS_PATHELLIPSIS, 7, 38, 216, 10, ID_PATH, 0x82, L"");
	p = control(p, LBS_NOTIFY | LBS_SORT | LBS_NOINTEGRALHEIGHT | WS_VSCROLL | WS_BORDER | WS_TABSTOP, 7, 51, 216, 154, ID_LIST, 0x83, L"");
	p = control(p, BS_PUSHBUTTON | WS_TABSTOP, 7, 211, 70, 14, ID_NEW, 0x80, L"&Make New Folder");
	p = control(p, BS_DEFPUSHBUTTON | WS_TABSTOP, 119, 211, 50, 14, IDOK, 0x80, L"OK");
	p = control(p, BS_PUSHBUTTON | WS_TABSTOP, 173, 211, 50, 14, IDCANCEL, 0x80, L"Cancel");
	if (DialogBoxIndirectParamW(self, (LPCDLGTEMPLATEW)t, b->hwndOwner, proc, (LPARAM)&s) != 1 || !s.ok) return NULL;
	if (b->pszDisplayName) { const WCHAR *k = wcsrchr(s.sel, '\\'); wcs_copy(b->pszDisplayName, k && k[1] ? k + 1 : s.sel, MAX_PATH); }
	return idl_of(s.sel);
}
EXPORT LPITEMIDLIST WINAPI SHBrowseForFolderA(LPBROWSEINFOA a)
{
	WCHAR n[MAX_PATH] = { 0 };
	if (!a) return NULL;
	AUTOFREE WCHAR *t = a->lpszTitle ? wide_of(CP_ACP, a->lpszTitle, -1) : NULL;
	BROWSEINFOW b = { .hwndOwner = a->hwndOwner, .pidlRoot = a->pidlRoot, .pszDisplayName = n, .lpszTitle = t, .ulFlags = a->ulFlags, .lpfn = a->lpfn, .lParam = a->lParam };
	LPITEMIDLIST r = SHBrowseForFolderW(&b);
	if (r && a->pszDisplayName) to_ansi(n, a->pszDisplayName, MAX_PATH);
	return r;
}
EXPORT int WINAPI PickIconDlg(HWND w, PWSTR p, UINT n, int *i) { UNUSED(w); UNUSED(p); UNUSED(n); UNUSED(i); return 0; }
EXPORT int WINAPI RestartDialog(HWND w, PCWSTR s, DWORD f) { UNUSED(w); UNUSED(s); UNUSED(f); return IDCANCEL; }
