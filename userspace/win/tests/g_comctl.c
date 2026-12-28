/* SPDX-License-Identifier: EUPL-1.2 */
/* g_comctl.c: comctl32.dll: each control is made, filled, asked, and told to change */
#include "gtest.h"
#include <commctrl.h>
#include <prsht.h>

static HWND top;
static int seen[16], veto;                      /* what the parent was told */
enum { N_CHANGE, N_EXPAND, N_DISP, N_CLICK, N_DELETE, N_TAB, N_CMD };
static WCHAR given[64];
static int ended;                               /* how long the text of the edited label was, -1 none */
static LRESULT CALLBACK parent(HWND h, UINT m, WPARAM w, LPARAM l)
{
	const NMHDR *n = (NMHDR *)l;
	if (m == WM_COMMAND) seen[N_CMD]++;
	if (m == WM_NOTIFY) switch (n->code) {
	case TVN_SELCHANGEDW: case LVN_ITEMCHANGED: seen[N_CHANGE]++; break;
	case TVN_ITEMEXPANDINGW: seen[N_EXPAND]++; return veto;
	case TVN_DELETEITEMW: case LVN_DELETEITEM: seen[N_DELETE]++; break;
	case LVN_ENDLABELEDITW: { const WCHAR *x = ((NMLVDISPINFOW *)l)->item.pszText; ended = x ? lstrlenW(x) : -1; return TRUE; }
	case LVN_ENDLABELEDITA: { const char *x = ((NMLVDISPINFOA *)l)->item.pszText; ended = x ? (int)strlen(x) : -1; return TRUE; }
	case TVN_ENDLABELEDITW: { const WCHAR *x = ((NMTVDISPINFOW *)l)->item.pszText; ended = x ? lstrlenW(x) : -1; return FALSE; }
	case TCN_SELCHANGE: seen[N_TAB]++; break;
	case LVN_GETDISPINFOW: { NMLVDISPINFOW *d = (NMLVDISPINFOW *)l; seen[N_DISP]++; if (d->item.mask & LVIF_TEXT) wsprintfW(d->item.pszText, L"row %d", d->item.iItem); return 0; }
	case TVN_GETDISPINFOW: { NMTVDISPINFOW *d = (NMTVDISPINFOW *)l; if (d->item.mask & TVIF_TEXT) wsprintfW(d->item.pszText, L"asked"); return 0; }
	}
	return DefWindowProcW(h, m, w, l);
}
static HWND child(const WCHAR *cls, DWORD st) { return CreateWindowExW(0, cls, L"", WS_CHILD | WS_VISIBLE | st, 0, 0, 300, 200, top, (HMENU)7, NULL, NULL); }
static int same(const WCHAR *a, const WCHAR *b) { return !lstrcmpW(a, b); }

static HTREEITEM put(HWND t, HTREEITEM up, HTREEITEM after, const WCHAR *s, LPARAM p) { TVINSERTSTRUCTW i = { .hParent = up, .hInsertAfter = after }; i.item.mask = TVIF_TEXT | TVIF_PARAM; i.item.pszText = (WCHAR *)s; i.item.lParam = p; return (HTREEITEM)SendMessageW(t, TVM_INSERTITEMW, 0, (LPARAM)&i); }
static const WCHAR *name(HWND t, HTREEITEM h) { TVITEMW i = { .mask = TVIF_TEXT, .hItem = h, .pszText = given, .cchTextMax = COUNT(given) }; given[0] = 0; SendMessageW(t, TVM_GETITEMW, 0, (LPARAM)&i); return given; }
static int CALLBACK by_param(LPARAM a, LPARAM b, LPARAM p) { (void)p; return (int)(a - b); }
static void tree(void)
{
	HWND t = child(WC_TREEVIEWW, TVS_HASBUTTONS | TVS_HASLINES | TVS_LINESATROOT);
	HTREEITEM b = put(t, TVI_ROOT, TVI_LAST, L"b", 2), a = put(t, TVI_ROOT, TVI_FIRST, L"a", 3), c = put(t, TVI_ROOT, TVI_SORT, L"c", 1), k = put(t, b, TVI_LAST, L"kid", 9);
	CHECK(t && a && b && c && k);
	CHECK(SendMessageW(t, TVM_GETCOUNT, 0, 0) == 4);
	CHECK((HTREEITEM)SendMessageW(t, TVM_GETNEXTITEM, TVGN_ROOT, 0) == a && (HTREEITEM)SendMessageW(t, TVM_GETNEXTITEM, TVGN_NEXT, (LPARAM)a) == b && (HTREEITEM)SendMessageW(t, TVM_GETNEXTITEM, TVGN_CHILD, (LPARAM)b) == k && (HTREEITEM)SendMessageW(t, TVM_GETNEXTITEM, TVGN_PARENT, (LPARAM)k) == b);
	CHECK(same(name(t, k), L"kid"));
	RECT r;
	*(HTREEITEM *)&r = k;
	CHECK(!SendMessageW(t, TVM_GETITEMRECT, TRUE, (LPARAM)&r));                     /* its parent is closed */
	veto = 1;
	SendMessageW(t, TVM_EXPAND, TVE_EXPAND, (LPARAM)b);
	CHECK(seen[N_EXPAND] == 1 && !(SendMessageW(t, TVM_GETITEMSTATE, (WPARAM)b, TVIS_EXPANDED) & TVIS_EXPANDED));
	veto = 0;
	seen[N_CHANGE] = 0;
	/* choosing what is inside opens the way to it */
	CHECK(SendMessageW(t, TVM_SELECTITEM, TVGN_CARET, (LPARAM)k) && seen[N_CHANGE] == 1);
	CHECK(SendMessageW(t, TVM_GETITEMSTATE, (WPARAM)b, TVIS_EXPANDED) & TVIS_EXPANDED);
	*(HTREEITEM *)&r = k;
	CHECK(SendMessageW(t, TVM_GETITEMRECT, TRUE, (LPARAM)&r) && r.right > r.left);
	TVHITTESTINFO h = { .pt = { (r.left + r.right) / 2, (r.top + r.bottom) / 2 } };
	CHECK((HTREEITEM)SendMessageW(t, TVM_HITTEST, 0, (LPARAM)&h) == k && h.flags & TVHT_ONITEMLABEL);
	TVSORTCB s = { TVI_ROOT, by_param, 0 };
	SendMessageW(t, TVM_SORTCHILDRENCB, 0, (LPARAM)&s);
	CHECK((HTREEITEM)SendMessageW(t, TVM_GETNEXTITEM, TVGN_ROOT, 0) == c);
	HTREEITEM q = put(t, TVI_ROOT, TVI_LAST, LPSTR_TEXTCALLBACKW, 0);
	CHECK(same(name(t, q), L"asked"));
	seen[N_DELETE] = 0;
	SendMessageW(t, TVM_DELETEITEM, 0, (LPARAM)b);
	CHECK(seen[N_DELETE] == 2 && SendMessageW(t, TVM_GETCOUNT, 0, 0) == 3 && (HTREEITEM)SendMessageW(t, TVM_GETNEXTITEM, TVGN_CARET, 0) != k);
	UpdateWindow(t);
	DestroyWindow(t);
}
static WCHAR *long_text(void) { static WCHAR b[3001]; for (int i = 0; i < 3000; i++) b[i] = 'a' + i % 26; return b; }
static int CALLBACK backwards(LPARAM a, LPARAM b, LPARAM p) { (void)p; return (int)(b - a); }
static int row(HWND l, int i, const WCHAR *s, LPARAM p) { LVITEMW it = { .mask = LVIF_TEXT | LVIF_PARAM, .iItem = i, .pszText = (WCHAR *)s, .lParam = p }; return (int)SendMessageW(l, LVM_INSERTITEMW, 0, (LPARAM)&it); }
static const WCHAR *cell(HWND l, int i, int sub) { LVITEMW it = { .iSubItem = sub, .pszText = given, .cchTextMax = COUNT(given) }; given[0] = 0; SendMessageW(l, LVM_GETITEMTEXTW, i, (LPARAM)&it); return given; }
static void list(void)
{
	HWND l = child(WC_LISTVIEWW, LVS_REPORT | LVS_SHOWSELALWAYS);
	for (int i = 0; i < 3; i++) { LVCOLUMNW c = { .mask = LVCF_TEXT | LVCF_WIDTH, .cx = 60 + i, .pszText = L"col" }; CHECK(SendMessageW(l, LVM_INSERTCOLUMNW, i, (LPARAM)&c) == i); }
	CHECK(row(l, 0, L"one", 1) == 0 && row(l, 1, L"three", 3) == 1 && row(l, 1, L"two", 2) == 1);
	LVITEMW it = { .iSubItem = 2, .pszText = L"far" };
	CHECK(SendMessageW(l, LVM_SETITEMTEXTW, 1, (LPARAM)&it) && same(cell(l, 1, 2), L"far") && same(cell(l, 1, 1), L"") && same(cell(l, 1, 0), L"two"));
	CHECK(SendMessageW(l, LVM_GETCOLUMNWIDTH, 2, 0) == 62 && SendMessageW((HWND)SendMessageW(l, LVM_GETHEADER, 0, 0), HDM_GETITEMCOUNT, 0, 0) == 3);
	seen[N_CHANGE] = 0;
	it = (LVITEMW){ .state = LVIS_SELECTED | LVIS_FOCUSED, .stateMask = LVIS_SELECTED | LVIS_FOCUSED };
	SendMessageW(l, LVM_SETITEMSTATE, 2, (LPARAM)&it);
	CHECK(seen[N_CHANGE] == 1 && SendMessageW(l, LVM_GETSELECTEDCOUNT, 0, 0) == 1 && SendMessageW(l, LVM_GETNEXTITEM, (WPARAM)-1, LVNI_SELECTED) == 2);
	/* what is chosen moves with its line */
	CHECK(SendMessageW(l, LVM_SORTITEMS, 0, (LPARAM)backwards) && same(cell(l, 0, 0), L"three") && SendMessageW(l, LVM_GETNEXTITEM, (WPARAM)-1, LVNI_SELECTED) == 0 && SendMessageW(l, LVM_GETNEXTITEM, (WPARAM)-1, LVNI_FOCUSED) == 0);
	LVFINDINFOW f = { .flags = LVFI_PARTIAL, .psz = L"tw" };
	CHECK(SendMessageW(l, LVM_FINDITEMW, (WPARAM)-1, (LPARAM)&f) == 1);
	SendMessageW(l, LVM_SETEXTENDEDLISTVIEWSTYLE, 0, LVS_EX_CHECKBOXES);
	CHECK((SendMessageW(l, LVM_GETITEMSTATE, 0, LVIS_STATEIMAGEMASK) >> 12) == 1);
	SendMessageW(l, LVM_DELETECOLUMN, 1, 0);
	CHECK(same(cell(l, 1, 1), L"far"));
	/* an item that asks for its text is asked for its other columns too */
	CHECK(row(l, 3, LPSTR_TEXTCALLBACKW, 4) == 3 && same(cell(l, 3, 0), L"row 3") && same(cell(l, 3, 1), L"row 3"));
	SendMessageW(l, LVM_DELETEALLITEMS, 0, 0);
	CHECK(!SendMessageW(l, LVM_GETITEMCOUNT, 0, 0));
	DestroyWindow(l);
	/* the owner keeps the data: a million lines cost nothing */
	l = child(WC_LISTVIEWW, LVS_REPORT | LVS_OWNERDATA);
	SendMessageW(l, LVM_SETITEMCOUNT, 1000000, 0);
	CHECK(SendMessageW(l, LVM_GETITEMCOUNT, 0, 0) == 1000000 && same(cell(l, 999999, 0), L"row 999999"));
	SendMessageW(l, LVM_ENSUREVISIBLE, 999999, FALSE);
	CHECK(SendMessageW(l, LVM_GETTOPINDEX, 0, 0) + SendMessageW(l, LVM_GETCOUNTPERPAGE, 0, 0) == 1000000);
	DestroyWindow(l);
}
/* a line that is being renamed, while the lines change */
static void labels(void)
{
	HWND l = child(WC_LISTVIEWW, LVS_REPORT | LVS_EDITLABELS), e;
	LVCOLUMNW c = { .mask = LVCF_TEXT | LVCF_WIDTH, .cx = 100, .pszText = L"col" };
	for (int i = 0; i < 3; i++) { c.pszText = L"col"; SendMessageW(l, LVM_INSERTCOLUMNW, i, (LPARAM)&c); }
	for (int what = 0; what < 4; what++) {
		SendMessageW(l, LVM_DELETEALLITEMS, 0, 0);
		row(l, 0, L"one", 1); row(l, 1, L"two", 2); row(l, 2, L"three", 3);
		SetFocus(l);
		e = (HWND)SendMessageW(l, LVM_EDITLABELW, 1, 0);
		CHECK(e != NULL);
		SetWindowTextW(e, L"changed");
		if (what == 0) row(l, 0, L"new", 0);
		if (what == 1) SendMessageW(l, LVM_DELETEITEM, 0, 0);
		if (what == 2) SendMessageW(l, LVM_SORTITEMS, 0, (LPARAM)backwards);
		if (what == 3) SendMessageW(l, LVM_DELETEALLITEMS, 0, 0);
		CHECK(!SendMessageW(l, LVM_GETEDITCONTROL, 0, 0) && !IsWindow(e), "%d ", what);
		SetFocus(top);
		int wrong = 0, n = (int)SendMessageW(l, LVM_GETITEMCOUNT, 0, 0);
		for (int i = 0; i < n; i++) { LVITEMW it = { .mask = LVIF_PARAM, .iItem = i }; SendMessageW(l, LVM_GETITEMW, 0, (LPARAM)&it); wrong += it.lParam != 2 && same(cell(l, i, 0), L"changed"); }
		CHECK(!wrong, "%d ", what);
	}
	/* a long text goes out whole */
	row(l, 0, L"one", 1);
	for (int ansi = 0; ansi < 2; ansi++) {
		SendMessageW(l, LVM_SETUNICODEFORMAT, !ansi, 0);
		SetFocus(l);
		e = (HWND)SendMessageW(l, LVM_EDITLABELW, 0, 0);
		SetWindowTextW(e, long_text());
		ended = -2;
		SetFocus(top);
		for (MSG m; PeekMessageW(&m, NULL, 0, 0, PM_REMOVE); ) DispatchMessageW(&m);
		CHECK(ended == 3000, "%d %d ", ansi, ended);
	}
	/* the order of columns names each once */
	HWND h = (HWND)SendMessageW(l, LVM_GETHEADER, 0, 0);
	int good[3] = { 2, 0, 1 }, twice[3] = { 1, 1, 0 }, past[3] = { 0, 1, 3 }, neg[3] = { 0, -1, 2 }, now[3] = { 0 };
	CHECK(SendMessageW(h, HDM_SETORDERARRAY, 3, (LPARAM)good) && !SendMessageW(h, HDM_SETORDERARRAY, 3, (LPARAM)twice) && !SendMessageW(h, HDM_SETORDERARRAY, 3, (LPARAM)past) && !SendMessageW(h, HDM_SETORDERARRAY, 3, (LPARAM)neg));
	SendMessageW(h, HDM_GETORDERARRAY, 3, (LPARAM)now);
	CHECK(!memcmp(now, good, sizeof now));
	DestroyWindow(l);
	HWND t = child(WC_TREEVIEWW, TVS_EDITLABELS);
	HTREEITEM a = put(t, TVI_ROOT, TVI_LAST, L"a", 1);
	SetFocus(t);
	e = (HWND)SendMessageW(t, TVM_EDITLABELW, 0, (LPARAM)a);
	SetWindowTextW(e, long_text());
	ended = -2;
	SendMessageW(t, TVM_ENDEDITLABELNOW, FALSE, 0);
	CHECK(ended == 3000, "%d ", ended);
	DestroyWindow(t);
}
static void tabs(void)
{
	HWND t = child(WC_TABCONTROLW, 0);
	for (int i = 0; i < 3; i++) { TCITEMW it = { .mask = TCIF_TEXT | TCIF_PARAM, .pszText = L"page", .lParam = i * 10 }; CHECK(SendMessageW(t, TCM_INSERTITEMW, i, (LPARAM)&it) == i); }
	CHECK(SendMessageW(t, TCM_GETCURSEL, 0, 0) == 0);
	RECT r, a = { 0, 0, 100, 100 }, b = a;
	CHECK(SendMessageW(t, TCM_GETITEMRECT, 1, (LPARAM)&r) && r.left > 0 && r.bottom > r.top);
	SendMessageW(t, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM((r.left + r.right) / 2, (r.top + r.bottom) / 2));
	SendMessageW(t, WM_LBUTTONUP, 0, 0);
	CHECK(SendMessageW(t, TCM_GETCURSEL, 0, 0) == 1 && seen[N_TAB] == 1);
	SendMessageW(t, TCM_ADJUSTRECT, TRUE, (LPARAM)&b);
	SendMessageW(t, TCM_ADJUSTRECT, FALSE, (LPARAM)&b);
	CHECK(EqualRect(&a, &b));
	TCITEMW it = { .mask = TCIF_PARAM };
	CHECK(SendMessageW(t, TCM_GETITEMW, 2, (LPARAM)&it) && it.lParam == 20);
	DestroyWindow(t);
}
static void bars(void)
{
	HWND s = CreateStatusWindowW(WS_CHILD | WS_VISIBLE, L"ready", top, 9), t;
	int p[2] = { 100, -1 }, q[2] = { 0 };
	CHECK(SendMessageW(s, SB_SETPARTS, 2, (LPARAM)p) && SendMessageW(s, SB_GETPARTS, 2, (LPARAM)q) == 2 && q[0] == 100 && q[1] == -1);
	SendMessageW(s, SB_SETTEXTW, 1, (LPARAM)L"two");
	CHECK(LOWORD(SendMessageW(s, SB_GETTEXTW, 1, (LPARAM)given)) == 3 && same(given, L"two"));
	RECT r, c;
	GetWindowRect(s, &r); GetWindowRect(top, &c);
	CHECK(r.bottom - r.top > 10 && r.bottom <= c.bottom);
	t = child(TOOLBARCLASSNAMEW, CCS_NORESIZE | TBSTYLE_FLAT);
	SendMessageW(t, TB_BUTTONSTRUCTSIZE, sizeof(TBBUTTON), 0);
	TBBUTTON b[3] = { { .idCommand = 100, .fsState = TBSTATE_ENABLED, .fsStyle = BTNS_CHECK }, { .fsStyle = BTNS_SEP }, { .idCommand = 101, .fsState = TBSTATE_ENABLED } };
	CHECK(SendMessageW(t, TB_ADDBUTTONSW, 3, (LPARAM)b) && SendMessageW(t, TB_BUTTONCOUNT, 0, 0) == 3 && SendMessageW(t, TB_COMMANDTOINDEX, 101, 0) == 2);
	CHECK(SendMessageW(t, TB_GETRECT, 100, (LPARAM)&r) && r.right > r.left);
	seen[N_CMD] = 0;
	SendMessageW(t, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(r.left + 3, r.top + 3));
	SendMessageW(t, WM_LBUTTONUP, 0, MAKELPARAM(r.left + 3, r.top + 3));
	CHECK(seen[N_CMD] == 1 && SendMessageW(t, TB_ISBUTTONCHECKED, 100, 0));
	/* a picture that does not exist adds none */
	TBADDBITMAP nothing = { NULL, 0 };
	CHECK(SendMessageW(t, TB_ADDBITMAP, 1, (LPARAM)&nothing) == -1);
	DestroyWindow(t);
	t = child(TRACKBAR_CLASSW, 0);
	SendMessageW(t, TBM_SETRANGE, FALSE, MAKELPARAM(5, 50));
	SendMessageW(t, TBM_SETPOS, FALSE, 99);
	CHECK(SendMessageW(t, TBM_GETPOS, 0, 0) == 50);
	DestroyWindow(t);
	t = child(PROGRESS_CLASSW, 0);
	SendMessageW(t, PBM_SETRANGE32, 0, 1000);
	SendMessageW(t, PBM_SETPOS, 400, 0);
	CHECK(SendMessageW(t, PBM_DELTAPOS, 100, 0) == 400 && SendMessageW(t, PBM_GETPOS, 0, 0) == 500);
	DestroyWindow(t);
	HWND e = child(L"Edit", 0);
	t = child(UPDOWN_CLASSW, UDS_SETBUDDYINT | UDS_ALIGNRIGHT);
	SendMessageW(t, UDM_SETBUDDY, (WPARAM)e, 0);
	SendMessageW(t, UDM_SETRANGE32, 0, 20);
	SendMessageW(t, UDM_SETPOS32, 0, 12);
	GetWindowTextW(e, given, COUNT(given));
	CHECK(same(given, L"12"));
	SetWindowTextW(e, L"7");
	CHECK(SendMessageW(t, UDM_GETPOS32, 0, 0) == 7);
	DestroyWindow(t);
	DestroyWindow(e);
}
static LRESULT CALLBACK sub(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR data)
{
	if (m == WM_USER + 5) return DefSubclassProc(h, m, w, l) * 10 + (LRESULT)id;
	if (m == WM_NCDESTROY) { ++*(int *)data; RemoveWindowSubclass(h, sub, id); }
	return DefSubclassProc(h, m, w, l);
}
static int CALLBACK num(void *a, void *b, LPARAM p) { (void)p; return (int)((INT_PTR)a - (INT_PTR)b); }
static void rest(void)
{
	HWND w = child(L"Static", 0);
	int gone = 0;
	CHECK(SetWindowSubclass(w, sub, 1, (DWORD_PTR)&gone) && SetWindowSubclass(w, sub, 2, (DWORD_PTR)&gone));
	CHECK(SendMessageW(w, WM_USER + 5, 0, 0) == 12);                                 /* the last one is asked first */
	DestroyWindow(w);
	CHECK(gone == 2);
	HIMAGELIST l = ImageList_Create(16, 16, ILC_COLOR32 | ILC_MASK, 1, 1);
	CHECK(ImageList_ReplaceIcon(l, -1, LoadIconW(NULL, (LPCWSTR)IDI_ERROR)) == 0 && ImageList_ReplaceIcon(l, -1, NULL) == -1 && ImageList_GetImageCount(l) == 1);
	int cx, cy;
	CHECK(ImageList_GetIconSize(l, &cx, &cy) && cx == 16 && cy == 16);
	/* red is the see-through colour: what lies below stays */
	HDC s = GetDC(NULL), dc = CreateCompatibleDC(s);
	HBITMAP b = CreateCompatibleBitmap(s, 16, 16), o;
	RECT all = { 0, 0, 16, 16 }, half = { 0, 0, 8, 16 };
	HBRUSH red = CreateSolidBrush(RGB(255, 0, 0)), green = CreateSolidBrush(RGB(0, 255, 0)), blue = CreateSolidBrush(RGB(0, 0, 255));
	o = SelectObject(dc, b);
	FillRect(dc, &all, red); FillRect(dc, &half, green);
	SelectObject(dc, o);
	CHECK(ImageList_AddMasked(l, b, RGB(255, 0, 0)) == 1);
	SelectObject(dc, b);
	FillRect(dc, &all, blue);
	ImageList_Draw(l, 1, dc, 0, 0, ILD_TRANSPARENT);
	CHECK(GetPixel(dc, 3, 3) == RGB(0, 255, 0) && GetPixel(dc, 12, 3) == RGB(0, 0, 255), "%06lx %06lx ", GetPixel(dc, 3, 3), GetPixel(dc, 12, 3));
	SelectObject(dc, o);
	CHECK(ImageList_Remove(l, 0) && ImageList_GetImageCount(l) == 1 && ImageList_Destroy(l));
	HDPA a = DPA_Create(4);
	for (INT_PTR i = 0; i < 100; i++) DPA_InsertPtr(a, DA_LAST, (void *)(i * 37 % 100 + 1));
	DPA_Sort(a, num, 0);
	int bad = 0;
	for (int i = 0; i < 100; i++) bad += DPA_GetPtr(a, i) != (void *)(INT_PTR)(i + 1);
	CHECK(!bad && DPA_Search(a, (void *)50, 0, num, 0, DPAS_SORTED) == 49 && DPA_DeletePtr(a, 0) == (void *)1 && DPA_Destroy(a));
	/* a field with a frame keeps its width when its height is corrected */
	w = child(WC_COMBOBOXEXW, WS_BORDER | CBS_DROPDOWN);
	RECT q;
	for (int i = 0; i < 5; i++) SetWindowPos(w, NULL, 0, 0, 200, 60 + i, SWP_NOMOVE | SWP_NOZORDER);
	GetWindowRect(w, &q);
	CHECK(q.right - q.left == 200 && q.bottom - q.top > 12 && q.bottom - q.top < 60, "%ld %ld ", q.right - q.left, q.bottom - q.top);
	DestroyWindow(w);
	/* a list box in order, asked by halves as grids do */
	w = child(L"ListBox", LBS_STANDARD);
	for (int i = 0; i < 400; i++) { wsprintfW(given, L"%05d-%03d|A%d", i * 7 % 40, i * 7 / 40 % 10, i); SendMessageW(w, LB_ADDSTRING, 0, (LPARAM)given); }
	WCHAR was[64] = L"";
	bad = 0;
	for (int i = 0; i < 400; i++) { SendMessageW(w, LB_GETTEXT, i, (LPARAM)given); given[9] = 0; bad += lstrcmpW(was, given) > 0; lstrcpyW(was, given); }
	CHECK(!bad, "%d ", bad);
	CHECK(SendMessageW(w, LB_FINDSTRING, (WPARAM)-1, (LPARAM)L"00021-") >= 0);
	DestroyWindow(w);
}
/* pages: the second may refuse to be left, the third never wants to be shown */
static struct { DLGTEMPLATE t; WORD menu, cls; WCHAR title[6]; } form = { { WS_POPUP | WS_CAPTION, 0, 0, 0, 0, 200, 90 }, 0, 0, L"First" };
static int stay, invalid, told[4][2], made;             /* [page][applied, reset] */
static HWND sheet_now;
static INT_PTR CALLBACK page(HWND h, UINT m, WPARAM w, LPARAM l)
{
	int i = (int)GetWindowLongPtrW(h, DWLP_USER);
	LRESULT r = 0;
	(void)w;
	if (m == WM_INITDIALOG) { SetWindowLongPtrW(h, DWLP_USER, ((PROPSHEETPAGEW *)l)->lParam); sheet_now = GetParent(h); made++; return TRUE; }
	if (m != WM_NOTIFY) return FALSE;
	switch (((NMHDR *)l)->code) {
	case PSN_SETACTIVE: r = i == 3 ? -1 : 0; break;
	case PSN_KILLACTIVE: r = i == 2 && stay; break;
	case PSN_APPLY: told[i][0]++; r = i == 2 && invalid ? PSNRET_INVALID : PSNRET_NOERROR; break;
	case PSN_RESET: told[i][1]++; break;
	default: return FALSE;
	}
	SetWindowLongPtrW(h, DWLP_MSGRESULT, r);
	return TRUE;
}
static int step;
static VOID CALLBACK later(HWND h, UINT m, UINT_PTR id, DWORD t) { (void)h; (void)m; (void)t; KillTimer(NULL, id); SendMessageW(sheet_now, PSM_PRESSBUTTON, step, 0); }
static void sheets(void)
{
	PROPSHEETPAGEW p[3];
	for (int i = 0; i < 3; i++) p[i] = (PROPSHEETPAGEW){ .dwSize = sizeof *p, .dwFlags = PSP_DLGINDIRECT | (i ? PSP_USETITLE : 0), .pResource = &form.t, .pszTitle = L"Other", .pfnDlgProc = page, .lParam = i + 1 };
	PROPSHEETHEADERW c = { .dwSize = sizeof c, .dwFlags = PSH_PROPSHEETPAGE | PSH_MODELESS | PSH_PROPTITLE, .hwndParent = top, .pszCaption = L"Thing", .nPages = 3, .ppsp = p };
	HWND h = (HWND)PropertySheetW(&c), t;
	CHECK((INT_PTR)h > 0 && IsWindowVisible(h) && made == 1);
	t = (HWND)SendMessageW(h, PSM_GETTABCONTROL, 0, 0);
	TCITEMW it = { .mask = TCIF_TEXT, .pszText = given, .cchTextMax = COUNT(given) };
	CHECK(SendMessageW(t, TCM_GETITEMCOUNT, 0, 0) == 3 && SendMessageW(t, TCM_GETITEMW, 0, (LPARAM)&it) && same(given, L"First"));
	GetWindowTextW(h, given, COUNT(given));
	CHECK(same(given, L"Thing Properties"));
	HWND now = (HWND)SendMessageW(h, PSM_GETCURRENTPAGEHWND, 0, 0);
	RECT a, b;
	GetWindowRect(now, &a); GetWindowRect(h, &b);
	CHECK(IsWindowVisible(now) && a.left > b.left && a.right < b.right && a.top > b.top && a.bottom < b.bottom);
	HWND apply = GetDlgItem(h, 0x3021);
	CHECK(apply && !IsWindowEnabled(apply));
	SendMessageW(h, PSM_CHANGED, (WPARAM)now, 0);
	CHECK(IsWindowEnabled(apply));
	CHECK(SendMessageW(h, PSM_SETCURSEL, 1, 0) && made == 2 && !IsWindowVisible(now) && SendMessageW(t, TCM_GETCURSEL, 0, 0) == 1);
	stay = 1;
	CHECK(!SendMessageW(h, PSM_SETCURSEL, 0, 0) && SendMessageW(t, TCM_GETCURSEL, 0, 0) == 1);
	stay = 0;
	CHECK(!SendMessageW(h, PSM_SETCURSEL, 2, 0) && SendMessageW(t, TCM_GETCURSEL, 0, 0) == 1);
	invalid = 1;
	CHECK(!SendMessageW(h, PSM_APPLY, 0, 0) && IsWindowEnabled(apply));
	invalid = 0;
	CHECK(SendMessageW(h, PSM_APPLY, 0, 0) && told[1][0] == 2 && told[2][0] == 2 && !IsWindowEnabled(apply));
	SendMessageW(h, PSM_REMOVEPAGE, 1, 0);
	CHECK(SendMessageW(t, TCM_GETITEMCOUNT, 0, 0) == 2 && IsWindowVisible(now));
	SendMessageW(h, PSM_PRESSBUTTON, PSBTN_CANCEL, 0);
	CHECK(told[1][1] == 1 && !SendMessageW(h, PSM_GETCURRENTPAGEHWND, 0, 0));
	DestroyWindow(h);
	/* one that waits: the owner is off meanwhile, and the answer says whether anything was saved */
	c.dwFlags = PSH_PROPSHEETPAGE;
	step = PSBTN_OK; SetTimer(NULL, 0, 50, later);
	CHECK(PropertySheetW(&c) == 1 && IsWindowEnabled(top));
	step = PSBTN_CANCEL; SetTimer(NULL, 0, 50, later);
	CHECK(PropertySheetW(&c) == 0);
	/* a wizard: forwards, and done */
	c.dwFlags = PSH_PROPSHEETPAGE | PSH_WIZARD | PSH_MODELESS; c.nPages = 2;
	h = (HWND)PropertySheetW(&c);
	SendMessageW(h, PSM_PRESSBUTTON, PSBTN_NEXT, 0);
	CHECK((HWND)SendMessageW(h, PSM_INDEXTOHWND, 1, 0) == (HWND)SendMessageW(h, PSM_GETCURRENTPAGEHWND, 0, 0));
	SendMessageW(h, PSM_PRESSBUTTON, PSBTN_FINISH, 0);
	CHECK(!SendMessageW(h, PSM_GETCURRENTPAGEHWND, 0, 0) && SendMessageW(h, PSM_GETRESULT, 0, 0) == 1);
	DestroyWindow(h);
}
void start(void)
{
	WNDCLASSW c = { .lpfnWndProc = parent, .lpszClassName = L"g_comctl", .hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1) };
	RegisterClassW(&c);
	InitCommonControls();
	top = CreateWindowExW(0, L"g_comctl", L"controls", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 20, 20, 500, 400, NULL, NULL, NULL, NULL);
	tree(); list(); labels(); tabs(); bars(); rest(); sheets();
	done("g_comctl");
}
