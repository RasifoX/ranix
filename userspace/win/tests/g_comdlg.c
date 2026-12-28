/* SPDX-License-Identifier: EUPL-1.2 */
/* g_comdlg.c: the file and font dialogs of comdlg32.dll, worked by a timer: long names, many names, kinds, ANSI forms */
#include "gtest.h"
#include <commdlg.h>
#include <commctrl.h>
#include <dlgs.h>

static const WCHAR title[] = L"g_comdlg dialog";
static const WCHAR *typed;
static void (*act)(HWND);
static int boxes, ticks;
static WCHAR in[40000], result[40000], dir[MAX_PATH], seen[40000];

/* first what the test does, then what is typed and OK; a message is counted and ends it */
static VOID CALLBACK tick(HWND h, UINT m, UINT_PTR id, DWORD t)
{
	(void)h; (void)m; (void)id; (void)t;
	HWND d = FindWindowW(NULL, title), p;
	if (!d) return;
	while (GetWindow(d, GW_OWNER)) d = GetWindow(d, GW_OWNER);
	p = GetLastActivePopup(d);
	if (p && p != d) { boxes++; ticks = 100; SendMessageW(p, WM_COMMAND, IDCANCEL, 0); PostMessageW(p, WM_COMMAND, IDOK, 0); return; }
	if (++ticks == 2 && act) act(d);
	if (ticks == 3 && typed) { SetDlgItemTextW(d, edt1, typed); SetFocus(GetDlgItem(d, edt1)); PostMessageW(d, WM_COMMAND, IDOK, 0); }
	if ((ticks == 3 && !typed) || ticks > 40) PostMessageW(d, WM_COMMAND, IDCANCEL, 0);
}
static BOOL ask(BOOL save, const WCHAR *name, void (*what)(HWND), DWORD flags)
{
	OPENFILENAMEW o = { .lStructSize = sizeof o, .lpstrFile = result, .nMaxFile = COUNT(result), .lpstrTitle = title, .lpstrInitialDir = dir, .lpstrFilter = L"text\0*.txt\0log\0*.log\0", .Flags = flags | OFN_NOCHANGEDIR | OFN_EXPLORER };
	typed = name; act = what; boxes = ticks = 0; *result = 0;
	UINT_PTR t = SetTimer(NULL, 0, 30, tick);
	BOOL r = save ? GetSaveFileNameW(&o) : GetOpenFileNameW(&o);
	KillTimer(NULL, t);
	return r;
}
/* saved under all of that name, or refused with a message */
static BOOL whole(const WCHAR *name)
{
	if (!ask(TRUE, name, NULL, 0)) return boxes == 1;
	int n = lstrlenW(name), k = lstrlenW(result) - 4;
	if (k < n || lstrcmpW(result + k, L".txt")) return FALSE;
	result[k] = 0;
	return !lstrcmpW(result + k - n, name) && !boxes;
}
static void other_kind(HWND d)
{
	SetDlgItemTextW(d, edt1, L"C:\\my.dir\\name");
	SendDlgItemMessageW(d, cmb1, CB_SETCURSEL, 1, 0);
	SendMessageW(d, WM_COMMAND, MAKEWPARAM(cmb1, CBN_SELCHANGE), (LPARAM)GetDlgItem(d, cmb1));
	GetDlgItemTextW(d, edt1, seen, COUNT(seen));
}
static void mark_all(HWND d)
{
	LVITEMW i = { .state = LVIS_SELECTED, .stateMask = LVIS_SELECTED };
	SendDlgItemMessageW(d, lst1, LVM_SETITEMSTATE, (WPARAM)-1, (LPARAM)&i);
	GetDlgItemTextW(d, edt1, seen, COUNT(seen));
}
static WCHAR *file(int i) { static WCHAR b[MAX_PATH * 2]; wsprintfW(b, L"%s\\a name to be marked %03d.txt", dir, i); return b; }
void start(void)
{
	enum { N = 220 };
	WCHAR t[MAX_PATH];
	GetTempPathW(COUNT(t), t);
	wsprintfW(dir, L"%sg_comdlg.%d", t, (int)GetCurrentProcessId());
	CHECK(CreateDirectoryW(dir, NULL));

	/* a name that is saved is the one that was typed */
	CHECK(ask(TRUE, L"plain", NULL, 0) && !lstrcmpW(result + lstrlenW(dir), L"\\plain.txt") && !boxes);
	for (int k = 1000; k <= 5000; k += 1000) {
		for (int i = 0; i < k + 50; i++) in[i] = 'a' + i % 26;
		in[k + 50] = 0;
		CHECK(whole(in), "%d: %d, %d long ", k, boxes, lstrlenW(result));
		in[0] = 'C'; in[1] = ':'; in[2] = '\\';
		CHECK(whole(in), "%d: %d, %d long ", k, boxes, lstrlenW(result));
	}
	/* a dot in a folder's name is not an ending */
	ask(TRUE, NULL, other_kind, 0);
	CHECK(!lstrcmpW(seen, L"C:\\my.dir\\name"));

	/* many names: all, or none */
	for (int i = 0; i < N; i++) CloseHandle(CreateFileW(file(i), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL));
	ask(FALSE, NULL, mark_all, OFN_ALLOWMULTISELECT);
	int q = 0;
	for (const WCHAR *s = seen; *s; s++) q += *s == '"';
	CHECK(q == 2 * N, "%d ", q);
	lstrcpyW(in, seen);
	CHECK(ask(FALSE, in, NULL, OFN_ALLOWMULTISELECT | OFN_FILEMUSTEXIST) && !lstrcmpW(result, dir));
	q = 0;
	for (const WCHAR *s = result + lstrlenW(result) + 1; *s; s += lstrlenW(s) + 1) q++;
	CHECK(q == N, "%d ", q);
	wsprintfW(in, L"\"%s\" \"C:\\elsewhere.txt\"", file(1));
	CHECK(!ask(FALSE, in, NULL, OFN_ALLOWMULTISELECT) && boxes == 1, "%d ", boxes);

	/* ANSI: what does not fit is cut, with its end */
	char a[600] = "", leaf[8];
	memset(leaf, 'x', sizeof leaf);
	OPENFILENAMEA o = { .lStructSize = sizeof o, .lpstrFile = a, .nMaxFile = sizeof a, .lpstrFileTitle = leaf, .nMaxFileTitle = 5, .lpstrTitle = "g_comdlg dialog", .Flags = OFN_NOCHANGEDIR };
	typed = L"abcdefgh"; act = NULL; boxes = ticks = 0;
	UINT_PTR id = SetTimer(NULL, 0, 30, tick);
	CHECK(GetSaveFileNameA(&o) && !memcmp(leaf, "abcd\0xxx", 8), "%.8s ", leaf);
	KillTimer(NULL, id);

	for (int i = 0; i < N; i++) DeleteFileW(file(i));
	CHECK(RemoveDirectoryW(dir));
	done("g_comdlg");
}
