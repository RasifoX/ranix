/* SPDX-License-Identifier: EUPL-1.2 */
/* main.c: classes, what all controls do alike, text, fonts, small pictures */
#include "cc.h"

HINSTANCE self;

BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID r)
{
	UNUSED(r);
	if (why != DLL_PROCESS_ATTACH) return TRUE;
	self = h;
	DisableThreadLibraryCalls(h);
	/* the classes are there as soon as the DLL is: programs with a manifest never call InitCommonControls */
	toolbar_init(); rebar_init(); tab_init(); status_init(); tooltip_init(); tree_init(); header_init(); list_init();
	updown_init(); track_init(); progress_init(); link_init(); comboex_init(); hotkey_init(); pager_init(); ip_init(); nativefont_init();
	return TRUE;
}
EXPORT void WINAPI InitCommonControls(void) { }
EXPORT WINBOOL WINAPI InitCommonControlsEx(const INITCOMMONCONTROLSEX *i) { return i && i->dwSize == sizeof *i; }
EXPORT LANGID WINAPI GetMUILanguage(void) { return GetUserDefaultUILanguage(); }
EXPORT void WINAPI InitMUILanguage(LANGID l) { UNUSED(l); }
struct dllversion { DWORD cbSize, dwMajorVersion, dwMinorVersion, dwBuildNumber, dwPlatformID; };
EXPORT HRESULT WINAPI DllGetVersion(struct dllversion *v)
{
	if (!v || v->cbSize < sizeof *v) return E_INVALIDARG;
	v->dwMajorVersion = 6; v->dwMinorVersion = 10; v->dwBuildNumber = 19041; v->dwPlatformID = 2;
	return S_OK;
}
EXPORT WINBOOL WINAPI _TrackMouseEvent(LPTRACKMOUSEEVENT t) { return TrackMouseEvent(t); }

void cc_class(const WCHAR *name, WNDPROC p, UINT style, int cursor)
{
	WNDCLASSEXW c = { .cbSize = sizeof c, .style = style | CS_GLOBALCLASS, .lpfnWndProc = p, .cbWndExtra = sizeof(void *), .hInstance = self, .hCursor = cursor ? LoadCursorW(NULL, MAKEINTRESOURCEW(cursor)) : NULL, .lpszClassName = name };
	RegisterClassExW(&c);
}

/* ---- what every control has ---------------------------------------------------------------------------------------------- */

void *base_new(HWND h, SIZE_T size)
{
	struct base *b = mem_get(size);
	if (!b) return NULL;
	b->h = h;
	HWND p = GetParent(h);
	b->ansi = p && SendMessageW(p, WM_NOTIFYFORMAT, (WPARAM)h, NF_QUERY) == NFR_ANSI;
	SetWindowLongPtrW(h, 0, (LONG_PTR)b);
	return b;
}
void base_free(void *p) { struct base *b = p; if (b) SetWindowLongPtrW(b->h, 0, 0); mem_put(b); }

LRESULT base_proc(struct base *b, HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	switch (m) {
	case WM_SETFONT: b->font = (HFONT)wp; if (LOWORD(lp)) InvalidateRect(h, NULL, TRUE); return 0;
	case WM_GETFONT: return (LRESULT)b->font;
	case WM_NOTIFYFORMAT: if (lp == NF_REQUERY) { HWND p = GetParent(h); b->ansi = p && SendMessageW(p, WM_NOTIFYFORMAT, (WPARAM)h, NF_QUERY) == NFR_ANSI; return b->ansi ? NFR_ANSI : NFR_UNICODE; } break;
	case CCM_SETUNICODEFORMAT: { BOOL o = !b->ansi; b->ansi = !wp; return o; }
	case CCM_GETUNICODEFORMAT: return !b->ansi;
	case CCM_SETVERSION: { int o = b->version; b->version = (int)wp; return o; }
	case CCM_GETVERSION: return b->version;
	case CCM_SETWINDOWTHEME: case CCM_DPISCALE: return 0;
	case WM_ENABLE: InvalidateRect(h, NULL, TRUE); break;
	}
	return DefWindowProcW(h, m, wp, lp);
}

LRESULT notify_to(HWND to, struct base *b, UINT code, void *hdr)
{
	NMHDR only, *n = hdr ? hdr : &only;
	if (!to) return 0;
	n->hwndFrom = b->h;
	n->idFrom = (UINT_PTR)GetWindowLongPtrW(b->h, GWLP_ID);
	n->code = code;
	return SendMessageW(to, WM_NOTIFY, n->idFrom, (LPARAM)n);
}
LRESULT notify(struct base *b, UINT code, void *hdr) { return notify_to(GetParent(b->h), b, code, hdr); }

/* ---- text -------------------------------------------------------------------------------------------------------------------- */

WCHAR *text_in(const void *s, BOOL ansi)
{
	if (!s || IS_CB(s)) return (WCHAR *)s;
	return ansi ? wide_of(CP_ACP, s, -1) : wcs_dup(s);
}
void text_free(WCHAR *s) { if (!IS_CB(s)) mem_put(s); }
int text_out(const WCHAR *s, void *buf, int max, BOOL ansi)
{
	s = txt(s);
	if (!buf || max <= 0) return 0;
	if (!ansi) { wcs_copy(buf, s, (SIZE_T)max); return (int)wcslen(buf); }
	AUTOFREE char *a = ansi_of(CP_ACP, s, -1);
	char *d = buf;
	int i = 0;
	for (; a && i + 1 < max && a[i]; i++) d[i] = a[i];
	d[i] = 0;
	return i;
}

/* ---- drawing --------------------------------------------------------------------------------------------------------------------- */

int dpi_now(void) { static int d; if (!d) { HDC dc = GetDC(NULL); d = GetDeviceCaps(dc, LOGPIXELSY); ReleaseDC(NULL, dc); if (d < 48) d = 96; } return d; }
HFONT font_of(const struct base *b)
{
	static HFONT f;
	if (b && b->font) return b->font;
	if (!f) { NONCLIENTMETRICSW n = { .cbSize = sizeof n }; if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof n, &n, 0)) f = CreateFontIndirectW(&n.lfMessageFont); if (!f) f = GetStockObject(DEFAULT_GUI_FONT); }
	return f;
}

int font_height(HFONT f)
{
	TEXTMETRICW t = { .tmHeight = 16 };
	HDC dc = CreateCompatibleDC(NULL);
	HGDIOBJ o = SelectObject(dc, f);
	GetTextMetricsW(dc, &t);
	SelectObject(dc, o);
	DeleteDC(dc);
	return t.tmHeight;
}
SIZE text_size(HFONT f, const WCHAR *s, int n)
{
	SIZE z = { 0, 0 };
	HDC dc = CreateCompatibleDC(NULL);
	HGDIOBJ o = SelectObject(dc, f);
	GetTextExtentPoint32W(dc, s, n < 0 ? (int)wcslen(s) : n, &z);
	SelectObject(dc, o);
	DeleteDC(dc);
	return z;
}
void fill(HDC dc, const RECT *r, COLORREF c)
{
	COLORREF o = SetBkColor(dc, c);
	ExtTextOutW(dc, 0, 0, ETO_OPAQUE, r, NULL, 0, NULL);
	SetBkColor(dc, o);
}
void hline(HDC dc, int a, int b, int y, COLORREF c) { fill(dc, &(RECT){ a, y, b, y + 1 }, c); }
void vline(HDC dc, int x, int a, int b, COLORREF c) { fill(dc, &(RECT){ x, a, x + 1, b }, c); }
void frame(HDC dc, const RECT *r, COLORREF c)
{
	if (rc_empty(r)) return;
	hline(dc, r->left, r->right, r->top, c); hline(dc, r->left, r->right, r->bottom - 1, c);
	vline(dc, r->left, r->top, r->bottom, c); vline(dc, r->right - 1, r->top, r->bottom, c);
}
void arrow(HDC dc, const RECT *r, int dir, COLORREF c)
{
	int s = max(min(scale(4), min(rc_w(r), rc_h(r)) / 2), 2), x = (r->left + r->right) / 2, y = (r->top + r->bottom) / 2;
	for (int i = 0; i < s; i++) switch (dir) {
	case 0: hline(dc, x - i, x + i + 1, y - s / 2 + i, c); break;
	case 1: hline(dc, x - i, x + i + 1, y + s / 2 - i, c); break;
	case 2: vline(dc, x - s / 2 + i, y - i, y + i + 1, c); break;
	default: vline(dc, x + s / 2 - i, y - i, y + i + 1, c);
	}
}
void track_leave(HWND h) { TRACKMOUSEEVENT t = { sizeof t, TME_LEAVE, h, 0 }; TrackMouseEvent(&t); }

HDC buf_begin(struct buf *b, HWND h, HDC given)
{
	memset(b, 0, sizeof *b);
	b->h = h;
	b->own = !given;
	b->to = given ? given : BeginPaint(h, &b->ps);
	GetClientRect(h, &b->r);
	if (!b->to) return NULL;
	b->dc = rc_empty(&b->r) ? NULL : CreateCompatibleDC(b->to);
	b->b = b->dc ? CreateCompatibleBitmap(b->to, rc_w(&b->r), rc_h(&b->r)) : NULL;
	if (!b->b) { if (b->dc) DeleteDC(b->dc); b->dc = NULL; return NULL; }
	b->old = SelectObject(b->dc, b->b);
	if (b->own) IntersectClipRect(b->dc, b->ps.rcPaint.left, b->ps.rcPaint.top, b->ps.rcPaint.right, b->ps.rcPaint.bottom);
	SetBkMode(b->dc, TRANSPARENT);
	return b->dc;
}
void buf_end(struct buf *b)
{
	if (b->dc) {
		BitBlt(b->to, 0, 0, rc_w(&b->r), rc_h(&b->r), b->dc, 0, 0, SRCCOPY);
		SelectObject(b->dc, b->old);
		DeleteObject(b->b);
		DeleteDC(b->dc);
	}
	if (b->own) EndPaint(b->h, &b->ps);
}

/* ---- the field that changes the text of an item ------------------------------------------------------------------------------------ */

static LRESULT CALLBACK label_proc(HWND h, UINT m, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR done)
{
	UNUSED(id);
	switch (m) {
	case WM_GETDLGCODE: return DLGC_WANTALLKEYS | DLGC_WANTCHARS | DLGC_WANTARROWS;
	case WM_KEYDOWN:
		if (wp == VK_RETURN) { label_end(h, TRUE); return 0; }
		if (wp == VK_ESCAPE) { label_end(h, FALSE); return 0; }
		break;
	case WM_CHAR: if (wp == '\r' || wp == 27) return 0; break;
	case WM_KILLFOCUS: if (!done) { LRESULT r = DefSubclassProc(h, m, wp, lp); PostMessageW(h, WM_CC_EDITED, 0, 0); return r; } break;
	case WM_CC_EDITED: label_end(h, TRUE); return 0;
	case WM_NCDESTROY: RemoveWindowSubclass(h, label_proc, 1); break;
	}
	return DefSubclassProc(h, m, wp, lp);
}
HWND label_edit(HWND owner, const RECT *r, const WCHAR *s, HFONT f)
{
	HWND e = CreateWindowExW(0, L"Edit", s, WS_CHILD | WS_BORDER | WS_CLIPSIBLINGS | ES_AUTOHSCROLL, r->left, r->top, rc_w(r), rc_h(r), owner, NULL, self, NULL);
	if (!e) return NULL;
	SendMessageW(e, WM_SETFONT, (WPARAM)f, 0);
	SetWindowSubclass(e, label_proc, 1, 0);
	return e;
}
void label_end(HWND e, BOOL take)
{
	/* only once: the end takes the focus away, which is an end too */
	DWORD_PTR done = 0;
	if (!GetWindowSubclass(e, label_proc, 1, &done) || done) return;
	SetWindowSubclass(e, label_proc, 1, 1);
	HWND o = GetParent(e);
	BOOL focus = GetFocus() == e;
	SendMessageW(o, WM_CC_EDITED, take, (LPARAM)e);
	if (IsWindow(e)) DestroyWindow(e);
	if (focus && IsWindow(o)) SetFocus(o);
}

/* ---- icons --------------------------------------------------------------------------------------------------------------------------------- */

EXPORT HRESULT WINAPI LoadIconWithScaleDown(HINSTANCE i, PCWSTR n, int cx, int cy, HICON *o)
{
	if (!o) return E_INVALIDARG;
	*o = NULL;
	if (!n) return E_INVALIDARG;
	*o = LoadImageW(i, n, IMAGE_ICON, cx, cy, !i && !IS_INTRESOURCE(n) ? LR_LOADFROMFILE : 0);
	return *o ? S_OK : HRESULT_FROM_WIN32(ERROR_RESOURCE_TYPE_NOT_FOUND);
}
EXPORT HRESULT WINAPI LoadIconMetric(HINSTANCE i, PCWSTR n, int lims, HICON *o)
{
	BOOL big = lims == LIM_LARGE;
	return LoadIconWithScaleDown(i, n, GetSystemMetrics(big ? SM_CXICON : SM_CXSMICON), GetSystemMetrics(big ? SM_CYICON : SM_CYSMICON), o);
}

/* ---- subclassing: a list of procedures before the window's own ------------------------------------------------------------------------- */

struct sub { SUBCLASSPROC p; UINT_PTR id; DWORD_PTR data; };
struct subs { WNDPROC was; int n, room, depth, at; BOOL gone; struct sub *v; };
static const WCHAR subprop[] = L"CC32SubclassInfo";

static LRESULT CALLBACK sub_proc(HWND, UINT, WPARAM, LPARAM);
static struct subs *subs_of(HWND h) { return GetPropW(h, subprop); }
static void subs_end(HWND h, struct subs *s)
{
	if (s->depth || (s->n && !s->gone)) return;
	/* somebody else may have put a procedure in front of ours: then it stays, with an empty list */
	if (!s->gone && (WNDPROC)GetWindowLongPtrW(h, GWLP_WNDPROC) != sub_proc) return;
	if (!s->gone) SetWindowLongPtrW(h, GWLP_WNDPROC, (LONG_PTR)s->was);
	RemovePropW(h, subprop);
	mem_put(s->v);
	mem_put(s);
}
/* at: the procedures below that index are still to be asked, the newest first */
static LRESULT sub_call(struct subs *s, int at, HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	while (at > 0 && (at > s->n || !s->v[at - 1].p)) at--;
	int was = s->at;
	LRESULT r;
	s->at = at - 1;
	if (at > 0) { struct sub c = s->v[at - 1]; r = c.p(h, m, wp, lp, c.id, c.data); }
	else r = CallWindowProcW(s->was, h, m, wp, lp);
	s->at = was;
	return r;
}
static LRESULT CALLBACK sub_proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	struct subs *s = subs_of(h);
	if (!s) return DefWindowProcW(h, m, wp, lp);
	s->depth++;
	LRESULT r = sub_call(s, s->n, h, m, wp, lp);
	s->depth--;
	if (m == WM_NCDESTROY && !s->depth) s->gone = TRUE;
	if (!s->depth) {
		int k = 0;
		for (int i = 0; i < s->n; i++) if (s->v[i].p) s->v[k++] = s->v[i];
		s->n = k;
		subs_end(h, s);
	}
	return r;
}
EXPORT WINBOOL WINAPI SetWindowSubclass(HWND h, SUBCLASSPROC p, UINT_PTR id, DWORD_PTR data)
{
	if (!p || !IsWindow(h) || GetWindowThreadProcessId(h, NULL) != GetCurrentThreadId()) return FALSE;
	struct subs *s = subs_of(h);
	if (!s) {
		if (!(s = mem_get(sizeof *s))) return FALSE;
		SetPropW(h, subprop, s);
		s->was = (WNDPROC)SetWindowLongPtrW(h, GWLP_WNDPROC, (LONG_PTR)sub_proc);
	}
	for (int i = 0; i < s->n; i++) if (s->v[i].p == p && s->v[i].id == id) { s->v[i].data = data; return TRUE; }
	if (s->n == s->room) { void *g = mem_grow(s->v, (SIZE_T)(s->room + 4) * sizeof *s->v); if (!g) return FALSE; s->v = g; s->room += 4; }
	s->v[s->n++] = (struct sub){ p, id, data };
	return TRUE;
}
EXPORT WINBOOL WINAPI GetWindowSubclass(HWND h, SUBCLASSPROC p, UINT_PTR id, DWORD_PTR *data)
{
	const struct subs *s = subs_of(h);
	if (data) *data = 0;
	for (int i = 0; s && i < s->n; i++) if (s->v[i].p == p && s->v[i].id == id) { if (data) *data = s->v[i].data; return TRUE; }
	return FALSE;
}
EXPORT WINBOOL WINAPI RemoveWindowSubclass(HWND h, SUBCLASSPROC p, UINT_PTR id)
{
	struct subs *s = subs_of(h);
	for (int i = 0; s && i < s->n; i++) if (s->v[i].p == p && s->v[i].id == id) {
		if (s->depth) s->v[i].p = NULL;                 /* somebody walks through the list */
		else { memmove(&s->v[i], &s->v[i + 1], (SIZE_T)(s->n - i - 1) * sizeof *s->v); s->n--; subs_end(h, s); }
		return TRUE;
	}
	return FALSE;
}
EXPORT LRESULT WINAPI DefSubclassProc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	struct subs *s = subs_of(h);
	return s ? sub_call(s, s->at, h, m, wp, lp) : DefWindowProcW(h, m, wp, lp);
}

/* ---- small helpers from the first versions --------------------------------------------------------------------------------------------- */

EXPORT void WINAPI GetEffectiveClientRect(HWND h, LPRECT r, const INT *p)
{
	GetClientRect(h, r);
	for (p += 2; *p; p += 2) {
		HWND c = GetDlgItem(h, p[1]);
		RECT q;
		if (!c || !(style_of(c) & WS_VISIBLE)) continue;
		GetWindowRect(c, &q);
		MapWindowPoints(NULL, h, (POINT *)&q, 2);
		SubtractRect(r, r, &q);
	}
}
EXPORT WINBOOL WINAPI ShowHideMenuCtl(HWND h, UINT_PTR id, LPINT p)
{
	HMENU m = (HMENU)(INT_PTR)p[1];
	if (!(id & 0xffff)) return FALSE;
	for (int i = 0; p[i]; i += 2) if ((UINT_PTR)p[i] == id) {
		HWND c = GetDlgItem(h, p[i + 1]);
		BOOL on = c && !(style_of(c) & WS_VISIBLE);
		if (c) ShowWindow(c, on ? SW_SHOW : SW_HIDE);
		CheckMenuItem(m ? m : GetMenu(h), (UINT)id, on ? MF_CHECKED : MF_UNCHECKED);
		return TRUE;
	}
	return FALSE;
}
EXPORT void WINAPI MenuHelp(UINT msg, WPARAM wp, LPARAM lp, HMENU main, HINSTANCE i, HWND bar, UINT *ids)
{
	UNUSED(main); UNUSED(ids);
	if (msg != WM_MENUSELECT || !IsWindow(bar)) return;
	WCHAR t[256];
	if (HIWORD(wp) == 0xffff && !lp) { SendMessageW(bar, SB_SIMPLE, FALSE, 0); return; }
	*t = 0;
	if (!(HIWORD(wp) & (MF_POPUP | MF_SEPARATOR))) LoadStringW(i, LOWORD(wp), t, COUNT(t));
	SendMessageW(bar, SB_SETTEXTW, SB_SIMPLEID | SBT_NOBORDERS, (LPARAM)t);
	SendMessageW(bar, SB_SIMPLE, TRUE, 0);
}
static UINT dragmsg(void) { static UINT m; if (!m) m = RegisterWindowMessageW(L"commctrl_DragListMsg"); return m; }
EXPORT int WINAPI LBItemFromPt(HWND h, POINT p, WINBOOL scroll)
{
	RECT r;
	ScreenToClient(h, &p);
	GetClientRect(h, &r);
	if (PtInRect(&r, p)) { int i = (int)SendMessageW(h, LB_ITEMFROMPOINT, 0, MAKELPARAM(p.x, p.y)); return HIWORD(i) ? -1 : LOWORD(i); }
	if (scroll && p.x >= 0 && p.x < r.right) { int t = (int)SendMessageW(h, LB_GETTOPINDEX, 0, 0); SendMessageW(h, LB_SETTOPINDEX, (WPARAM)max(t + (p.y < 0 ? -1 : 1), 0), 0); }
	return -1;
}
EXPORT void WINAPI DrawInsert(HWND p, HWND h, int i)
{
	/* a mark left of the list */
	static HWND on; static RECT at;
	if (on) { InvalidateRect(on, &at, TRUE); UpdateWindow(on); on = NULL; }
	RECT r;
	if (i < 0 || SendMessageW(h, LB_GETITEMRECT, (WPARAM)i, (LPARAM)&r) == LB_ERR) return;
	MapWindowPoints(h, p, (POINT *)&r, 2);
	at = (RECT){ r.left - scale(14), r.top - scale(8), r.left - scale(2), r.top + scale(8) };
	HDC dc = GetDC(p);
	arrow(dc, &at, 3, SYS(WINDOWTEXT));
	ReleaseDC(p, dc);
	on = p;
}
static LRESULT CALLBACK drag_proc(HWND h, UINT m, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR drag)
{
	DRAGLISTINFO i = { 0, h, { 0, 0 } };
	HWND p = GetParent(h);
	#define ASK(code) (i.uNotification = (code), GetCursorPos(&i.ptCursor), SendMessageW(p, dragmsg(), (WPARAM)GetWindowLongPtrW(h, GWLP_ID), (LPARAM)&i))
	switch (m) {
	case WM_LBUTTONDOWN: {
		SetFocus(h);
		int k = (int)SendMessageW(h, LB_ITEMFROMPOINT, 0, lp);
		if (HIWORD(k)) return 0;
		SendMessageW(h, LB_SETCURSEL, (WPARAM)k, 0);
		SendMessageW(p, WM_COMMAND, MAKEWPARAM(GetWindowLongPtrW(h, GWLP_ID), LBN_SELCHANGE), (LPARAM)h);
		if (ASK(DL_BEGINDRAG)) { SetWindowSubclass(h, drag_proc, id, 1); SetCapture(h); SetTimer(h, 0x4c44, 50, NULL); }
		return 0;
	}
	case WM_TIMER: if (wp != 0x4c44) break; lp = 0; /* fall through */
	case WM_MOUSEMOVE: if (drag) { LRESULT c = ASK(DL_DRAGGING); SetCursor(LoadCursorW(NULL, (LPCWSTR)(c == DL_STOPCURSOR ? IDC_NO : IDC_ARROW))); return 0; } break;
	case WM_LBUTTONUP: case WM_RBUTTONDOWN: case WM_CANCELMODE:
		if (!drag) break;
		KillTimer(h, 0x4c44);
		SetWindowSubclass(h, drag_proc, id, 0);
		ReleaseCapture();
		ASK(m == WM_LBUTTONUP ? DL_DROPPED : DL_CANCELDRAG);
		return 0;
	case WM_KEYDOWN: if (drag && wp == VK_ESCAPE) { SendMessageW(h, WM_CANCELMODE, 0, 0); return 0; } break;
	case WM_GETDLGCODE: if (drag) return DLGC_WANTALLKEYS; break;
	case WM_NCDESTROY: RemoveWindowSubclass(h, drag_proc, id); break;
	}
	return DefSubclassProc(h, m, wp, lp);
}
EXPORT WINBOOL WINAPI MakeDragList(HWND h) { return SetWindowSubclass(h, drag_proc, 0x4c44, 0); }

EXPORT WINBOOL WINAPI Str_SetPtrW(LPWSTR *p, LPCWSTR s)
{
	LPWSTR n = NULL;
	if (s) { SIZE_T k = (wcslen(s) + 1) * 2; if (!(n = LocalAlloc(LMEM_FIXED, k))) return FALSE; memcpy(n, s, k); }
	if (*p) LocalFree(*p);
	*p = n;
	return TRUE;
}

/* scroll bars with another look: they have the one there is */
EXPORT WINBOOL WINAPI InitializeFlatSB(HWND h) { return IsWindow(h); }
EXPORT HRESULT WINAPI UninitializeFlatSB(HWND h) { UNUSED(h); return S_OK; }
EXPORT WINBOOL WINAPI FlatSB_EnableScrollBar(HWND h, int b, UINT a) { return EnableScrollBar(h, (UINT)b, a); }
EXPORT WINBOOL WINAPI FlatSB_ShowScrollBar(HWND h, int b, WINBOOL s) { return ShowScrollBar(h, b, s); }
EXPORT WINBOOL WINAPI FlatSB_GetScrollRange(HWND h, int b, LPINT a, LPINT z) { return GetScrollRange(h, b, a, z); }
EXPORT WINBOOL WINAPI FlatSB_GetScrollInfo(HWND h, int b, LPSCROLLINFO i) { return GetScrollInfo(h, b, i); }
EXPORT int WINAPI FlatSB_GetScrollPos(HWND h, int b) { return GetScrollPos(h, b); }
EXPORT WINBOOL WINAPI FlatSB_GetScrollProp(HWND h, int i, LPINT v) { UNUSED(h); UNUSED(i); if (v) *v = 0; return FALSE; }
#ifdef _WIN64                                   /* else the header gives the one above this name */
EXPORT WINBOOL WINAPI FlatSB_GetScrollPropPtr(HWND h, int i, PINT_PTR v) { UNUSED(h); UNUSED(i); if (v) *v = 0; return FALSE; }
#endif
EXPORT int WINAPI FlatSB_SetScrollPos(HWND h, int b, int p, WINBOOL r) { return SetScrollPos(h, b, p, r); }
EXPORT int WINAPI FlatSB_SetScrollInfo(HWND h, int b, LPSCROLLINFO i, WINBOOL r) { return SetScrollInfo(h, b, i, r); }
EXPORT int WINAPI FlatSB_SetScrollRange(HWND h, int b, int a, int z, WINBOOL r) { return SetScrollRange(h, b, a, z, r); }
EXPORT WINBOOL WINAPI FlatSB_SetScrollProp(HWND h, UINT i, INT_PTR v, WINBOOL r) { UNUSED(h); UNUSED(i); UNUSED(v); UNUSED(r); return FALSE; }
