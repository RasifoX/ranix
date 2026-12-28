/* SPDX-License-Identifier: EUPL-1.2 */
/* header.c: the titles over columns, whose widths can be pulled */
#include "cc.h"

struct col { int cx, fmt, image; WCHAR *text; LPARAM data; HBITMAP bmp; RECT r; };
struct head { struct base b; struct col *v; int *order; int n, room, hot, down, size, dx, was, margin; BOOL in, dragging; int target; HIMAGELIST il; };
static void place(struct head *t) { RECT c; int x = 0; GetClientRect(t->b.h, &c); for (int i = 0; i < t->n; i++) { struct col *k = &t->v[t->order[i]]; k->r = (RECT){ x, 0, x + k->cx, c.bottom }; x += k->cx; } }
static void again(struct head *t) { place(t); InvalidateRect(t->b.h, NULL, FALSE); }
static LRESULT tell(struct head *t, UINT w, UINT a, int i, int button)
{
	HDITEMW it = { .mask = HDI_WIDTH, .cxy = i >= 0 && i < t->n ? t->v[i].cx : 0 };
	NMHEADERW n = { .iItem = i, .iButton = button, .pitem = &it };
	LRESULT r = notify(&t->b, t->b.ansi ? a : w, &n);
	if ((w == HDN_ITEMCHANGINGW || w == HDN_TRACKW) && !r && i < t->n) t->v[i].cx = max(it.cxy, 0);
	return r;
}
/* on the border between two: the left one is pulled */
static int hit(const struct head *t, POINT p, UINT *f)
{
	RECT c;
	GetClientRect(t->b.h, &c);
	*f = HHT_NOWHERE;
	if (p.y < 0) *f = HHT_ABOVE; else if (p.y >= c.bottom) *f = HHT_BELOW;
	if (p.x < 0) *f |= HHT_TOLEFT; else if (p.x >= c.right) *f |= HHT_TORIGHT;
	if (*f != HHT_NOWHERE) return -1;
	int d = scale(4);
	for (int k = t->n - 1; k >= 0; k--) { int i = t->order[k]; if (abs(p.x - t->v[i].r.right) <= d && !(style_of(t->b.h) & HDS_NOSIZING) && !(t->v[i].fmt & HDF_FIXEDWIDTH)) { *f = t->v[i].cx ? HHT_ONDIVIDER : HHT_ONDIVOPEN; return i; } }
	for (int i = 0; i < t->n; i++) if (PtInRect(&t->v[i].r, p)) { *f = HHT_ONHEADER; return i; }
	return -1;
}
static void paint(struct head *t, HDC given)
{
	struct buf b;
	HDC dc = buf_begin(&b, t->b.h, given);
	if (dc) {
		fill(dc, &b.r, SYS(WINDOW));
		hline(dc, 0, b.r.right, b.r.bottom - 1, RGB(229, 229, 229));
		HGDIOBJ of = SelectObject(dc, font_of(&t->b));
		NMCUSTOMDRAW cd = { .dwDrawStage = CDDS_PREPAINT, .hdc = dc, .rc = b.r };
		LRESULT all = notify(&t->b, NM_CUSTOMDRAW, &cd);
		for (int i = 0; !(all & CDRF_SKIPDEFAULT) && i < t->n; i++) {
			const struct col *k = &t->v[i];
			RECT r = k->r;
			if (rc_empty(&r)) continue;
			BOOL press = i == t->down && t->in, hot = i == t->hot && style_of(t->b.h) & HDS_BUTTONS;
			SetTextColor(dc, SYS(WINDOWTEXT));
			cd = (NMCUSTOMDRAW){ .dwDrawStage = CDDS_ITEMPREPAINT, .hdc = dc, .rc = r, .dwItemSpec = (DWORD_PTR)i, .lItemlParam = k->data, .uItemState = press ? CDIS_SELECTED : hot ? CDIS_HOT : 0 };
			LRESULT c = all & CDRF_NOTIFYITEMDRAW ? notify(&t->b, NM_CUSTOMDRAW, &cd) : 0;
			if (c & CDRF_SKIPDEFAULT) continue;
			if (press || hot) fill(dc, &(RECT){ r.left, r.top, r.right, r.bottom - 1 }, press ? RGB(188, 220, 244) : RGB(217, 235, 249));
			vline(dc, r.right - 1, r.top, r.bottom, RGB(229, 229, 229));
			if (k->fmt & HDF_OWNERDRAW) { DRAWITEMSTRUCT d = { .CtlType = ODT_HEADER, .CtlID = (UINT)GetWindowLongPtrW(t->b.h, GWLP_ID), .itemID = (UINT)i, .itemAction = ODA_DRAWENTIRE, .itemState = press ? ODS_SELECTED : 0, .hwndItem = t->b.h, .hDC = dc, .rcItem = r, .itemData = (ULONG_PTR)k->data }; SendMessageW(GetParent(t->b.h), WM_DRAWITEM, d.CtlID, (LPARAM)&d); continue; }
			if (k->fmt & (HDF_SORTUP | HDF_SORTDOWN)) { RECT q = { r.left, r.top, r.right, r.top + scale(8) }; arrow(dc, &q, k->fmt & HDF_SORTUP ? 0 : 1, RGB(96, 96, 96)); }
			RECT q = { r.left + scale(6), r.top, r.right - scale(6), r.bottom };
			SIZE im = il_size(t->il);
			if (k->fmt & HDF_IMAGE && im.cx && k->image >= 0) { if (k->fmt & HDF_BITMAP_ON_RIGHT) { q.right -= im.cx; il_draw(t->il, k->image, dc, q.right, (r.top + r.bottom - im.cy) / 2, ILD_TRANSPARENT, FALSE); q.right -= scale(3); } else { il_draw(t->il, k->image, dc, q.left, (r.top + r.bottom - im.cy) / 2, ILD_TRANSPARENT, FALSE); q.left += im.cx + scale(3); } }
			if (!rc_empty(&q)) DrawTextW(dc, txt(k->text), -1, &q, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX | ((k->fmt & HDF_JUSTIFYMASK) == HDF_CENTER ? DT_CENTER : (k->fmt & HDF_JUSTIFYMASK) == HDF_RIGHT ? DT_RIGHT : 0));
			if (t->dragging && t->order[min(t->target, t->n - 1)] == i) { int x = t->target >= t->n ? r.right - 2 : r.left; fill(dc, &(RECT){ x, r.top, x + 2, r.bottom }, SYS(HIGHLIGHT)); }
		}
		SelectObject(dc, of);
	}
	buf_end(&b);
}
static void set(struct head *t, int i, const HDITEMW *o, BOOL ansi)
{
	struct col *k = &t->v[i];
	if (o->mask & HDI_WIDTH) k->cx = max(o->cxy, 0);
	if (o->mask & HDI_TEXT) { text_free(k->text); k->text = text_in(o->pszText, ansi); }
	if (o->mask & HDI_FORMAT) k->fmt = o->fmt;
	if (o->mask & HDI_LPARAM) k->data = o->lParam;
	if (o->mask & HDI_BITMAP) k->bmp = o->hbm;
	if (o->mask & HDI_IMAGE) k->image = o->iImage;
	if (o->mask & HDI_ORDER && o->iOrder >= 0 && o->iOrder < t->n) { int p = 0; while (t->order[p] != i) p++; memmove(&t->order[p], &t->order[p + 1], (SIZE_T)(t->n - p - 1) * sizeof(int)); memmove(&t->order[o->iOrder + 1], &t->order[o->iOrder], (SIZE_T)(t->n - 1 - o->iOrder) * sizeof(int)); t->order[o->iOrder] = i; }
}
static BOOL each_once(const struct head *t, const int *o)
{
	AUTOFREE BYTE *seen = mem_get((SIZE_T)t->n + 1);
	if (!seen || !o) return FALSE;
	memset(seen, 0, (SIZE_T)t->n + 1);
	for (int i = 0; i < t->n; i++) if (o[i] < 0 || o[i] >= t->n || seen[o[i]]++) return FALSE;
	return TRUE;
}
static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	struct head *t = state_of(h);
	int i = (int)wp;
	UINT f;
	if (!t && m != WM_NCCREATE) return DefWindowProcW(h, m, wp, lp);
	switch (m) {
	case WM_NCCREATE: if (!(t = base_new(h, sizeof *t))) return FALSE; t->hot = t->down = t->size = -1; break;
	case WM_NCDESTROY: for (i = 0; i < t->n; i++) text_free(t->v[i].text); mem_put(t->v); mem_put(t->order); base_free(t); return 0;
	case WM_ERASEBKGND: return 1;
	case WM_PAINT: case WM_PRINTCLIENT: paint(t, (HDC)wp); return 0;
	case WM_SIZE: again(t); return 0;
	case WM_SETCURSOR: { POINT p; GetCursorPos(&p); ScreenToClient(h, &p); hit(t, p, &f); SetCursor(LoadCursorW(NULL, (LPCWSTR)(f & (HHT_ONDIVIDER | HHT_ONDIVOPEN) ? IDC_SIZEWE : IDC_ARROW))); return TRUE; }
	case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: {
		POINT p = pt_of(lp);
		i = hit(t, p, &f);
		if (i < 0) return 0;
		if (f & (HHT_ONDIVIDER | HHT_ONDIVOPEN)) {
			if (m == WM_LBUTTONDBLCLK) { tell(t, HDN_DIVIDERDBLCLICKW, HDN_DIVIDERDBLCLICKA, i, 0); return 0; }
			if (tell(t, HDN_BEGINTRACKW, HDN_BEGINTRACKA, i, 0)) return 0;
			t->size = i; t->was = t->v[i].cx; t->dx = p.x - t->v[i].cx;
			SetCapture(h);
			return 0;
		}
		if (m == WM_LBUTTONDBLCLK) tell(t, HDN_ITEMDBLCLICKW, HDN_ITEMDBLCLICKA, i, 0);
		t->down = i; t->in = TRUE; t->dx = p.x;
		SetCapture(h);
		InvalidateRect(h, NULL, FALSE);
		return 0;
	}
	case WM_MOUSEMOVE: {
		POINT p = pt_of(lp);
		if (t->size >= 0) {
			int o = t->v[t->size].cx;
			t->v[t->size].cx = max(p.x - t->dx, 0);
			if (tell(t, HDN_ITEMCHANGINGW, HDN_ITEMCHANGINGA, t->size, 0)) { t->v[t->size].cx = o; return 0; }
			tell(t, HDN_TRACKW, HDN_TRACKA, t->size, 0);
			again(t);
			tell(t, HDN_ITEMCHANGEDW, HDN_ITEMCHANGEDA, t->size, 0);
			return 0;
		}
		i = hit(t, p, &f);
		if (t->down >= 0) {
			if (style_of(h) & HDS_DRAGDROP && !t->dragging && abs(p.x - t->dx) > GetSystemMetrics(SM_CXDRAG)) t->dragging = !tell(t, HDN_BEGINDRAG, HDN_BEGINDRAG, t->down, 0);
			if (t->dragging) { t->target = t->n; for (int k = 0; k < t->n; k++) if (p.x < (t->v[t->order[k]].r.left + t->v[t->order[k]].r.right) / 2) { t->target = k; break; } }
			t->in = i == t->down;
			InvalidateRect(h, NULL, FALSE);
			return 0;
		}
		if (!(f & HHT_ONHEADER)) i = -1;
		if (i != t->hot) { t->hot = i; InvalidateRect(h, NULL, FALSE); track_leave(h); }
		return 0;
	}
	case WM_MOUSELEAVE: t->hot = -1; InvalidateRect(h, NULL, FALSE); return 0;
	case WM_LBUTTONUP: {
		int k = t->down, s = t->size;
		BOOL d = t->dragging;
		t->down = t->size = -1; t->dragging = FALSE;
		ReleaseCapture();
		if (s >= 0) { tell(t, HDN_ENDTRACKW, HDN_ENDTRACKA, s, 0); return 0; }
		if (k < 0) return 0;
		InvalidateRect(h, NULL, FALSE);
		if (d) {
			int from = 0, to = t->target;
			while (t->order[from] != k) from++;
			if (to > from) to--;
			HDITEMW it = { .mask = HDI_ORDER, .iOrder = to };
			NMHEADERW n = { .iItem = k, .pitem = &it };
			if (!notify(&t->b, HDN_ENDDRAG, &n)) { set(t, k, &it, FALSE); again(t); }
		} else if (t->in && style_of(h) & HDS_BUTTONS) tell(t, HDN_ITEMCLICKW, HDN_ITEMCLICKA, k, 0);
		return 0;
	}
	case WM_CAPTURECHANGED: t->down = t->size = -1; t->dragging = FALSE; InvalidateRect(h, NULL, FALSE); return 0;
	case WM_RBUTTONUP: { NMHDR n; if (!notify(&t->b, NM_RCLICK, &n)) { POINT p = pt_of(lp); ClientToScreen(h, &p); SendMessageW(GetParent(h), WM_CONTEXTMENU, (WPARAM)h, MAKELPARAM(p.x, p.y)); } return 0; }
	case HDM_GETITEMCOUNT: return t->n;
	case HDM_INSERTITEMW: case HDM_INSERTITEMA: {
		const HDITEMW *o = (HDITEMW *)lp;
		if (t->n == t->room) { void *g = mem_grow(t->v, (SIZE_T)(t->room + 16) * sizeof *t->v), *g2 = g ? mem_grow(t->order, (SIZE_T)(t->room + 16) * sizeof(int)) : NULL; if (g) t->v = g; if (!g2) return -1; t->order = g2; t->room += 16; }
		if (i < 0 || i > t->n) i = t->n;
		memmove(&t->v[i + 1], &t->v[i], (SIZE_T)(t->n - i) * sizeof *t->v);
		t->v[i] = (struct col){ .image = -1 };
		for (int k = 0; k < t->n; k++) if (t->order[k] >= i) t->order[k]++;
		memmove(&t->order[i + 1], &t->order[i], (SIZE_T)(t->n - i) * sizeof(int));
		t->order[i] = i;
		t->n++;
		set(t, i, o, m == HDM_INSERTITEMA);
		again(t);
		return i;
	}
	case HDM_DELETEITEM: {
		if (i < 0 || i >= t->n) return FALSE;
		text_free(t->v[i].text);
		memmove(&t->v[i], &t->v[i + 1], (SIZE_T)(t->n - i - 1) * sizeof *t->v);
		int p = 0;
		while (t->order[p] != i) p++;
		memmove(&t->order[p], &t->order[p + 1], (SIZE_T)(t->n - p - 1) * sizeof(int));
		t->n--;
		for (int k = 0; k < t->n; k++) if (t->order[k] > i) t->order[k]--;
		t->hot = -1;
		again(t);
		return TRUE;
	}
	case HDM_GETITEMW: case HDM_GETITEMA: {
		HDITEMW *o = (HDITEMW *)lp;
		if (i < 0 || i >= t->n || !o) return FALSE;
		const struct col *k = &t->v[i];
		if (o->mask & HDI_WIDTH) o->cxy = k->cx;
		if (o->mask & HDI_TEXT) text_out(k->text, o->pszText, o->cchTextMax, m == HDM_GETITEMA);
		if (o->mask & HDI_FORMAT) o->fmt = k->fmt;
		if (o->mask & HDI_LPARAM) o->lParam = k->data;
		if (o->mask & HDI_BITMAP) o->hbm = k->bmp;
		if (o->mask & HDI_IMAGE) o->iImage = k->image;
		if (o->mask & HDI_ORDER) { int p = 0; while (t->order[p] != i) p++; o->iOrder = p; }
		return TRUE;
	}
	case HDM_SETITEMW: case HDM_SETITEMA: {
		if (i < 0 || i >= t->n) return FALSE;
		NMHEADERW n = { .iItem = i, .pitem = (HDITEMW *)lp };
		BOOL a = m == HDM_SETITEMA;
		if (notify(&t->b, a ? HDN_ITEMCHANGINGA : HDN_ITEMCHANGINGW, &n)) return FALSE;
		set(t, i, (HDITEMW *)lp, a);
		again(t);
		notify(&t->b, a ? HDN_ITEMCHANGEDA : HDN_ITEMCHANGEDW, &n);
		return TRUE;
	}
	case HDM_LAYOUT: {
		HDLAYOUT *l = (HDLAYOUT *)lp;
		int k = font_height(font_of(&t->b)) + scale(9);
		if (style_of(h) & HDS_HIDDEN) k = 0;
		*l->pwpos = (WINDOWPOS){ .hwnd = h, .x = l->prc->left, .y = l->prc->top, .cx = rc_w(l->prc), .cy = k, .flags = SWP_NOZORDER | SWP_NOACTIVATE };
		l->prc->top += k;
		return TRUE;
	}
	case HDM_HITTEST: { HDHITTESTINFO *o = (HDHITTESTINFO *)lp; return o->iItem = hit(t, o->pt, &o->flags); }
	case HDM_GETITEMRECT: if (i < 0 || i >= t->n) return FALSE; *(RECT *)lp = t->v[i].r; return TRUE;
	case HDM_SETIMAGELIST: { HIMAGELIST o = t->il; t->il = (HIMAGELIST)lp; InvalidateRect(h, NULL, FALSE); return (LRESULT)o; }
	case HDM_GETIMAGELIST: return (LRESULT)t->il;
	case HDM_ORDERTOINDEX: return i >= 0 && i < t->n ? t->order[i] : i;
	case HDM_GETORDERARRAY: for (int k = 0; k < min(i, t->n); k++) ((int *)lp)[k] = t->order[k]; return TRUE;
	case HDM_SETORDERARRAY: if (i != t->n || !each_once(t, (const int *)lp)) return FALSE; memcpy(t->order, (void *)lp, (SIZE_T)i * sizeof(int)); again(t); return TRUE;
	case HDM_SETBITMAPMARGIN: { int o = t->margin; t->margin = i; return o; }
	case HDM_GETBITMAPMARGIN: return t->margin;
	case HDM_CREATEDRAGIMAGE: case HDM_SETHOTDIVIDER: case HDM_SETFILTERCHANGETIMEOUT: case HDM_EDITFILTER: case HDM_CLEARFILTER: return 0;
	}
	return base_proc(&t->b, h, m, wp, lp);
}
void header_init(void) { cc_class(WC_HEADERW, proc, CS_DBLCLKS, 0); }
