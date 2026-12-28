/* SPDX-License-Identifier: EUPL-1.2 */
/* status.c: the bar at the lower edge of a window */
#include "cc.h"

#define MAXPARTS 256
struct part { int right; WCHAR *text; LPARAM data; UINT style; HICON icon; WCHAR *tip; };
struct bar { struct base b; int n; struct part p[MAXPARTS], simple; BOOL issimple; int minh; COLORREF bk; int bx, by, gap; };

static int grip(HWND h)
{
	HWND p = GetParent(h);
	return style_of(h) & SBARS_SIZEGRIP && !(p && IsZoomed(p)) ? GetSystemMetrics(SM_CXVSCROLL) : 0;
}
static int height(const struct bar *s) { return max(font_height(font_of(&s->b)) + 2 * s->by + scale(4), s->minh + 2 * s->by); }
static RECT part_rect(const struct bar *s, int i)
{
	RECT r;
	GetClientRect(s->b.h, &r);
	int left = i ? s->p[i - 1].right + s->gap : 0, right = s->p[i].right;
	if (right < 0 || right > r.right) right = r.right;
	return (RECT){ left, r.top + s->by, right, r.bottom };
}
static void part_paint(struct bar *s, HDC dc, const struct part *p, RECT r, int i)
{
	BOOL last = s->issimple || i == s->n - 1;
	if (p->style & SBT_POPOUT) DrawEdge(dc, &r, BDR_RAISEDINNER, BF_RECT);
	else if (!(p->style & SBT_NOBORDERS) && !last) vline(dc, r.right - 1, r.top + 1, r.bottom - 1, RGB(215, 215, 215));
	if (p->style & SBT_OWNERDRAW) {
		HWND o = GetParent(s->b.h);
		DRAWITEMSTRUCT d = { .CtlID = (UINT)GetWindowLongPtrW(s->b.h, GWLP_ID), .itemID = (UINT)i, .itemAction = ODA_DRAWENTIRE, .hwndItem = s->b.h, .hDC = dc, .rcItem = r, .itemData = (ULONG_PTR)p->data };
		InflateRect(&d.rcItem, -1, -1);
		SendMessageW(o, WM_DRAWITEM, d.CtlID, (LPARAM)&d);
		return;
	}
	RECT t = { r.left + scale(3), r.top, r.right - scale(3), r.bottom };
	if (p->icon) { int k = GetSystemMetrics(SM_CXSMICON); DrawIconEx(dc, t.left, (t.top + t.bottom - k) / 2, p->icon, k, k, 0, NULL, DI_NORMAL); t.left += k + scale(3); }
	if (!p->text || rc_empty(&t)) return;
	/* a tab begins what is centred, another what stands at the right */
	const WCHAR *q = p->text;
	UINT f[3] = { DT_LEFT, DT_CENTER, DT_RIGHT };
	SetTextColor(dc, SYS(BTNTEXT));
	for (int k = 0; k < 3; k++) {
		const WCHAR *e = p->style & SBT_NOTABPARSING ? NULL : wcschr(q, '\t');
		int n = e ? (int)(e - q) : (int)wcslen(q);
		if (n) DrawTextW(dc, q, n, &t, f[k] | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | (p->style & SBT_RTLREADING ? DT_RTLREADING : 0));
		if (!e) break;
		q = e + 1;
	}
}
static void paint(struct bar *s, HDC given)
{
	struct buf b;
	HDC dc = buf_begin(&b, s->b.h, given);
	if (dc) {
		fill(dc, &b.r, s->bk == CLR_DEFAULT ? SYS(BTNFACE) : s->bk);
		if (!(style_of(s->b.h) & CCS_NODIVIDER)) hline(dc, 0, b.r.right, 0, RGB(215, 215, 215));
		HGDIOBJ o = SelectObject(dc, font_of(&s->b));
		if (s->issimple) part_paint(s, dc, &s->simple, (RECT){ 0, s->by, b.r.right, b.r.bottom }, SB_SIMPLEID);
		else for (int i = 0; i < s->n; i++) { RECT r = part_rect(s, i); if (!rc_empty(&r)) part_paint(s, dc, &s->p[i], r, i); }
		SelectObject(dc, o);
		if (grip(s->b.h)) { RECT r = b.r; r.left = r.right - grip(s->b.h); DrawFrameControl(dc, &r, DFC_SCROLL, DFCS_SCROLLSIZEGRIP); }
	}
	buf_end(&b);
}
static void place(struct bar *s)
{
	HWND h = s->b.h, p = GetParent(h);
	DWORD st = style_of(h);
	RECT r, q;
	if (!p || st & CCS_NORESIZE) return;
	GetClientRect(p, &r);
	GetWindowRect(h, &q);
	MapWindowPoints(NULL, p, (POINT *)&q, 2);
	int k = height(s), x = 0, y = r.bottom - k, w = r.right;
	if (st & CCS_NOPARENTALIGN) { x = q.left; y = q.top; w = rc_w(&q); } else if ((st & 3) == CCS_TOP) y = 0;
	SetWindowPos(h, NULL, x, y, w, k, SWP_NOZORDER | SWP_NOACTIVATE);
}
static struct part *part_of(struct bar *s, UINT i) { return i == SB_SIMPLEID ? &s->simple : i < (UINT)s->n ? &s->p[i] : NULL; }
static void redraw(struct bar *s, UINT i)
{
	if ((i == SB_SIMPLEID) != s->issimple) return;
	RECT r = i == SB_SIMPLEID ? (RECT){ 0, 0, 32767, 32767 } : part_rect(s, (int)i);
	InvalidateRect(s->b.h, &r, FALSE);
	UpdateWindow(s->b.h);
}
static LRESULT text_set(struct bar *s, WPARAM wp, LPARAM lp, BOOL ansi)
{
	struct part *p = part_of(s, LOBYTE(wp));
	if (!p) return FALSE;
	WCHAR *t = wp & SBT_OWNERDRAW ? NULL : text_in((void *)lp, ansi);
	if (!(wp & SBT_OWNERDRAW) && p->style == (wp & 0xff00) && !wcscmp(txt(p->text), txt(t))) { text_free(t); return TRUE; }
	text_free(p->text);
	p->text = t;
	p->data = lp;
	p->style = wp & 0xff00;
	redraw(s, LOBYTE(wp));
	return TRUE;
}
static LRESULT mouse(struct bar *s, UINT code, LPARAM lp)
{
	NMMOUSE n = { .pt = pt_of(lp), .dwItemSpec = (DWORD_PTR)-1 };
	if (s->issimple) n.dwItemSpec = SB_SIMPLEID;
	else for (int i = 0; i < s->n; i++) { RECT r = part_rect(s, i); if (PtInRect(&r, n.pt)) n.dwItemSpec = (DWORD_PTR)i; }
	return notify(&s->b, code, &n);
}
static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	struct bar *s = state_of(h);
	if (!s && m != WM_NCCREATE) return DefWindowProcW(h, m, wp, lp);
	switch (m) {
	case WM_NCCREATE: {
		if (!(s = base_new(h, sizeof *s))) return FALSE;
		s->n = 1;
		s->p[0].right = -1;
		s->bk = CLR_DEFAULT;
		s->by = 2; s->gap = 2;
		DWORD st = style_of(h), up = GetParent(h) ? (DWORD)GetWindowLongPtrW(GetParent(h), GWL_STYLE) : 0;
		if (!(st & 3)) st |= CCS_BOTTOM;
		if (up & WS_THICKFRAME && (st & 3) != CCS_TOP) st |= SBARS_SIZEGRIP;
		SetWindowLongPtrW(h, GWL_STYLE, (LONG_PTR)(st & ~(DWORD)WS_BORDER));
		break;
	}
	case WM_CREATE: { const CREATESTRUCTW *c = (CREATESTRUCTW *)lp; if (c->lpszName) s->p[0].text = wcs_dup(c->lpszName); place(s); return 0; }
	case WM_NCDESTROY: for (int i = 0; i < MAXPARTS; i++) { text_free(s->p[i].text); mem_put(s->p[i].tip); } text_free(s->simple.text); base_free(s); return 0;
	case WM_ERASEBKGND: return 1;
	case WM_PAINT: case WM_PRINTCLIENT: paint(s, (HDC)wp); return 0;
	case WM_SIZE: if (!(style_of(h) & CCS_NORESIZE)) place(s); InvalidateRect(h, NULL, FALSE); return 0;
	case WM_SETFONT: s->b.font = (HFONT)wp; place(s); if (LOWORD(lp)) InvalidateRect(h, NULL, FALSE); return 0;
	case WM_SETTEXT: text_free(s->p[0].text); s->p[0].text = text_in((void *)lp, FALSE); redraw(s, 0); return TRUE;
	case WM_GETTEXT: return text_out(s->p[0].text, (void *)lp, (int)wp, FALSE);
	case WM_GETTEXTLENGTH: return (LRESULT)wcslen(txt(s->p[0].text));
	case WM_NCHITTEST:
		if (grip(h)) { RECT r; POINT p = pt_of(lp); ScreenToClient(h, &p); GetClientRect(h, &r); if (p.x >= r.right - grip(h) && p.y >= 0) return HTBOTTOMRIGHT; }
		return HTCLIENT;
	case WM_NCLBUTTONDOWN: if (wp == HTBOTTOMRIGHT) { PostMessageW(GetParent(h), WM_NCLBUTTONDOWN, wp, lp); return 0; } break;
	case WM_LBUTTONDOWN: return mouse(s, NM_CLICK, lp) * 0;
	case WM_LBUTTONDBLCLK: return mouse(s, NM_DBLCLK, lp) * 0;
	case WM_RBUTTONDOWN: return mouse(s, NM_RCLICK, lp) * 0;
	case WM_RBUTTONDBLCLK: return mouse(s, NM_RDBLCLK, lp) * 0;
	case SB_SETPARTS: {
		const INT *v = (INT *)lp;
		if (!v || wp < 1 || wp > MAXPARTS) return FALSE;
		for (int i = (int)wp; i < s->n; i++) { text_free(s->p[i].text); mem_put(s->p[i].tip); s->p[i] = (struct part){ 0 }; }
		s->n = (int)wp;
		for (int i = 0; i < s->n; i++) s->p[i].right = v[i];
		InvalidateRect(h, NULL, FALSE);
		return TRUE;
	}
	case SB_GETPARTS: { INT *v = (INT *)lp; for (int i = 0; v && i < (int)wp && i < s->n; i++) v[i] = s->p[i].right; return s->n; }
	case SB_SETTEXTW: return text_set(s, wp, lp, FALSE);
	case SB_SETTEXTA: return text_set(s, wp, lp, TRUE);
	case SB_GETTEXTLENGTHW: case SB_GETTEXTLENGTHA: { const struct part *p = part_of(s, (UINT)wp); return p ? MAKELONG(wcslen(txt(p->text)), p->style) : 0; }
	case SB_GETTEXTW: case SB_GETTEXTA: { const struct part *p = part_of(s, (UINT)wp); if (!p) return 0; if (p->style & SBT_OWNERDRAW) return p->data; int n = text_out(p->text, (void *)lp, 32767, m == SB_GETTEXTA); return MAKELONG(n, p->style); }
	case SB_SETMINHEIGHT: s->minh = (int)wp; return 0;
	case SB_SIMPLE: if (s->issimple != (wp != 0)) { s->issimple = wp != 0; notify(&s->b, SBN_SIMPLEMODECHANGE, NULL); InvalidateRect(h, NULL, FALSE); } return 0;
	case SB_ISSIMPLE: return s->issimple;
	case SB_GETRECT: if (wp >= (WPARAM)s->n || !lp) return FALSE; *(RECT *)lp = part_rect(s, (int)wp); return TRUE;
	case SB_GETBORDERS: { INT *v = (INT *)lp; if (!v) return FALSE; v[0] = 0; v[1] = s->by; v[2] = s->gap; return TRUE; }
	case SB_SETICON: { struct part *p = part_of(s, wp == (WPARAM)-1 ? SB_SIMPLEID : (UINT)wp); if (!p) return FALSE; p->icon = (HICON)lp; redraw(s, p == &s->simple ? SB_SIMPLEID : (UINT)wp); return TRUE; }
	case SB_GETICON: { const struct part *p = part_of(s, wp == (WPARAM)-1 ? SB_SIMPLEID : (UINT)wp); return p ? (LRESULT)p->icon : 0; }
	case SB_SETBKCOLOR: { COLORREF o = s->bk; s->bk = (COLORREF)lp; InvalidateRect(h, NULL, FALSE); return o; }
	case SB_SETTIPTEXTW: case SB_SETTIPTEXTA: { struct part *p = part_of(s, (UINT)wp); if (p) { mem_put(p->tip); p->tip = text_in((void *)lp, m == SB_SETTIPTEXTA); } return 0; }
	case SB_GETTIPTEXTW: case SB_GETTIPTEXTA: { const struct part *p = part_of(s, LOWORD(wp)); return p ? text_out(p->tip, (void *)lp, HIWORD(wp), m == SB_GETTIPTEXTA) : 0; }
	}
	return base_proc(&s->b, h, m, wp, lp);
}
EXPORT void WINAPI DrawStatusTextW(HDC dc, LPCRECT r, LPCWSTR s, UINT f)
{
	RECT q = *r;
	fill(dc, &q, SYS(BTNFACE));
	if (!(f & SBT_NOBORDERS)) DrawEdge(dc, &q, f & SBT_POPOUT ? BDR_RAISEDINNER : BDR_SUNKENOUTER, BF_RECT);
	int m = SetBkMode(dc, TRANSPARENT);
	q.left += scale(3);
	if (s) DrawTextW(dc, s, -1, &q, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
	SetBkMode(dc, m);
}
EXPORT void WINAPI DrawStatusTextA(HDC dc, LPCRECT r, LPCSTR s, UINT f) { AUTOFREE WCHAR *w = s ? wide_of(CP_ACP, s, -1) : NULL; DrawStatusTextW(dc, r, w, f); }
EXPORT HWND WINAPI CreateStatusWindowW(LONG st, LPCWSTR s, HWND p, UINT id) { return CreateWindowExW(0, STATUSCLASSNAMEW, s, (DWORD)st, 0, 0, 0, 0, p, (HMENU)(UINT_PTR)id, self, NULL); }
EXPORT HWND WINAPI CreateStatusWindowA(LONG st, LPCSTR s, HWND p, UINT id) { AUTOFREE WCHAR *w = s ? wide_of(CP_ACP, s, -1) : NULL; return CreateStatusWindowW(st, w, p, id); }
void status_init(void) { cc_class(STATUSCLASSNAMEW, proc, CS_DBLCLKS, 32512); }
