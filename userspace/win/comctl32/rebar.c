/* SPDX-License-Identifier: EUPL-1.2 */
/* rebar.c: bands with other bars in them, which can be moved */
#include "cc.h"

struct band { UINT style, id; COLORREF fg, bg; WCHAR *text; int image; HWND c; int minw, minh, cx, height, maxh, step, ideal, header; LPARAM data; HBITMAP back; RECT r; int row; };
struct rebar { struct base b; struct band *v; int n, room, h, rows; HIMAGELIST il; COLORREF fg, bg; int drag, dx, dwidth, hotc; BOOL moved, busy; HWND parent; };
#define GRIP scale(9)
#define CHEV scale(12)

static BOOL grip(const struct rebar *t, const struct band *b)
{
	if (b->style & RBBS_NOGRIPPER) return FALSE;
	if (b->style & RBBS_GRIPPERALWAYS) return TRUE;
	int n = 0;
	for (int i = 0; i < t->n; i++) n += !(t->v[i].style & RBBS_HIDDEN);
	return n > 1 && !(b->style & RBBS_FIXEDSIZE);
}
static int header(const struct rebar *t, const struct band *b)
{
	if (b->header >= 0 && b->style & 0x40000000) return b->header;
	int w = grip(t, b) ? GRIP : 0;
	if (b->image >= 0 && il_size(t->il).cx) w += il_size(t->il).cx + scale(3);
	if (b->text && !(b->style & RBBS_HIDETITLE)) w += text_size(font_of(&t->b), b->text, -1).cx + scale(6);
	return w;
}
static int band_min(const struct rebar *t, const struct band *b) { return header(t, b) + b->minw + (b->style & RBBS_USECHEVRON && b->ideal > b->minw ? CHEV : 0) + scale(2); }
static int band_height(const struct rebar *t, const struct band *b) { int h = b->style & RBBS_VARIABLEHEIGHT ? max(b->height, b->minh) : b->minh; if (b->text || b->image >= 0) h = max(h, font_height(font_of(&t->b))); return h + (style_of(t->b.h) & RBS_BANDBORDERS || TRUE ? 4 : 0); }
static BOOL chevron(const struct rebar *t, const struct band *b) { return b->style & RBBS_USECHEVRON && b->ideal && rc_w(&b->r) - header(t, b) - scale(2) < b->ideal; }
static RECT child_rect(const struct rebar *t, const struct band *b)
{
	RECT r = b->r;
	r.left += header(t, b);
	r.right -= scale(2) + (chevron(t, b) ? CHEV : 0);
	r.top += 2; r.bottom -= 2;
	if (!(b->style & RBBS_VARIABLEHEIGHT) || !b->height) { int h = min(max(b->minh, 0), rc_h(&r)); if (h) { r.top += (rc_h(&r) - h) / 2; r.bottom = r.top + h; } }
	return r;
}
static void layout(struct rebar *t, BOOL place)
{
	RECT c;
	HWND h = t->b.h;
	GetClientRect(h, &c);
	int width = max(c.right, 1), y = 0, row = 0, i = 0;
	while (i < t->n) {
		/* the bands of one row: as many as fit with their least width */
		int k = i, need = 0, hh = 0, seen = 0;
		for (; k < t->n; k++) {
			const struct band *b = &t->v[k];
			if (b->style & RBBS_HIDDEN) continue;
			int m = band_min(t, b);
			if (seen && (b->style & RBBS_BREAK || need + m > width)) break;
			need += m;
			hh = max(hh, band_height(t, b));
			seen++;
		}
		if (!seen) break;
		/* what each wants, then the rest to the last or taken from the last ones */
		int x = 0, left = seen, later = need;
		for (int j = i; j < k; j++) {
			struct band *b = &t->v[j];
			if (b->style & RBBS_HIDDEN) continue;
			int m = band_min(t, b), w = max(b->cx, m);
			later -= m;
			if (--left == 0) w = width - x; else w = max(min(w, width - x - later), m);
			b->r = (RECT){ x, y, x + w, y + hh };
			b->row = row;
			x += w;
		}
		y += hh;
		row++;
		i = k;
	}
	t->rows = row;
	int old = t->h;
	t->h = y;
	if (!place) return;
	t->busy = TRUE;
	for (int j = 0; j < t->n; j++) {
		struct band *b = &t->v[j];
		if (!b->c) continue;
		if (b->style & RBBS_HIDDEN) { ShowWindow(b->c, SW_HIDE); continue; }
		RECT r = child_rect(t, b);
		NMREBARCHILDSIZE n = { .uBand = (UINT)j, .wID = b->id, .rcChild = r, .rcBand = b->r };
		notify(&t->b, RBN_CHILDSIZE, &n);
		SetWindowPos(b->c, NULL, n.rcChild.left, n.rcChild.top, max(rc_w(&n.rcChild), 0), max(rc_h(&n.rcChild), 0), SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
	}
	if (!(style_of(h) & CCS_NORESIZE)) {
		HWND p = GetParent(h);
		RECT q, r;
		GetWindowRect(h, &q);
		int edge = rc_h(&q) - c.bottom, hh = max(t->h, 1) + edge;
		MapWindowPoints(NULL, p, (POINT *)&q, 2);
		GetClientRect(p, &r);
		DWORD st = style_of(h);
		int yy = st & CCS_NOPARENTALIGN ? q.top : (st & 3) == CCS_BOTTOM ? r.bottom - hh : (st & 3) == CCS_TOP ? 0 : q.top;
		if (hh != rc_h(&q) || yy != q.top) SetWindowPos(h, NULL, q.left, yy, rc_w(&q), hh, SWP_NOZORDER | SWP_NOACTIVATE);
	}
	t->busy = FALSE;
	InvalidateRect(h, NULL, TRUE);
	if (old != t->h) notify(&t->b, RBN_HEIGHTCHANGE, NULL);
}
static void paint(struct rebar *t, HDC given)
{
	struct buf b;
	HDC dc = buf_begin(&b, t->b.h, given);
	if (dc) {
		fill(dc, &b.r, t->bg == CLR_NONE || t->bg == CLR_DEFAULT ? SYS(BTNFACE) : t->bg);
		HGDIOBJ of = SelectObject(dc, font_of(&t->b));
		for (int i = 0; i < t->n; i++) {
			const struct band *a = &t->v[i];
			if (a->style & RBBS_HIDDEN) continue;
			RECT r = a->r;
			NMCUSTOMDRAW n = { .dwDrawStage = CDDS_ITEMPREPAINT, .hdc = dc, .rc = r, .dwItemSpec = (DWORD_PTR)i, .lItemlParam = a->data };
			if (notify(&t->b, NM_CUSTOMDRAW, &n) & CDRF_SKIPDEFAULT) continue;
			if (a->bg != CLR_NONE && a->bg != CLR_DEFAULT) fill(dc, &r, a->bg);
			if (style_of(t->b.h) & RBS_BANDBORDERS && a->row) hline(dc, r.left, r.right, r.top, RGB(215, 215, 215));
			int x = r.left;
			if (grip(t, a)) { for (int y = r.top + 5; y + 2 < r.bottom - 4; y += 4) fill(dc, &(RECT){ x + 3, y, x + 5, y + 2 }, RGB(180, 180, 180)); x += GRIP; }
			SIZE im = il_size(t->il);
			if (a->image >= 0 && im.cx) { il_draw(t->il, a->image, dc, x, (r.top + r.bottom - im.cy) / 2, ILD_TRANSPARENT, FALSE); x += im.cx + scale(3); }
			if (a->text && !(a->style & RBBS_HIDETITLE)) { RECT q = { x + scale(2), r.top, r.right, r.bottom }; SetTextColor(dc, a->fg != CLR_NONE && a->fg != CLR_DEFAULT ? a->fg : t->fg == CLR_NONE || t->fg == CLR_DEFAULT ? SYS(BTNTEXT) : t->fg); DrawTextW(dc, a->text, -1, &q, DT_SINGLELINE | DT_VCENTER); }
			if (chevron(t, a)) {
				RECT q = { r.right - CHEV, r.top + 2, r.right, r.bottom - 2 };
				if (t->hotc == i) { fill(dc, &q, HOTBACK); frame(dc, &q, HOTEDGE); }
				for (int k = 0; k < 2; k++) for (int j = 0; j < 3; j++) { int px = q.left + scale(3) + k * 3 + j, py = q.top + scale(5); fill(dc, &(RECT){ px, py + j, px + 1, py + j + 1 }, 0); fill(dc, &(RECT){ px, py + 4 - j, px + 1, py + 5 - j }, 0); }
			}
		}
		SelectObject(dc, of);
	}
	buf_end(&b);
}
static int hit(const struct rebar *t, POINT p, UINT *f)
{
	*f = RBHT_NOWHERE;
	for (int i = 0; i < t->n; i++) {
		const struct band *b = &t->v[i];
		if (b->style & RBBS_HIDDEN || !PtInRect(&b->r, p)) continue;
		RECT c = child_rect(t, b);
		*f = p.x < b->r.left + (grip(t, b) ? GRIP : 0) ? RBHT_GRABBER : p.x < c.left ? RBHT_CAPTION : chevron(t, b) && p.x >= b->r.right - CHEV ? RBHT_CHEVRON : RBHT_CLIENT;
		return i;
	}
	return -1;
}
static LRESULT set(struct rebar *t, int i, const REBARBANDINFOW *o, BOOL ansi)
{
	struct band *b = &t->v[i];
	if (o->fMask & RBBIM_STYLE) b->style = (b->style & 0x40000000) | (o->fStyle & ~0x40000000u);
	if (o->fMask & RBBIM_COLORS) { b->fg = o->clrFore; b->bg = o->clrBack; }
	if (o->fMask & RBBIM_TEXT) { text_free(b->text); b->text = text_in(o->lpText, ansi); if (b->text && !*txt(b->text)) { text_free(b->text); b->text = NULL; } }
	if (o->fMask & RBBIM_IMAGE) b->image = o->iImage;
	if (o->fMask & RBBIM_CHILD) { if (b->c && b->c != o->hwndChild) ShowWindow(b->c, SW_HIDE); b->c = o->hwndChild; if (b->c) SetParent(b->c, t->b.h); }
	if (o->fMask & RBBIM_CHILDSIZE) { b->minw = (int)o->cxMinChild; b->minh = (int)o->cyMinChild; if (b->style & RBBS_VARIABLEHEIGHT) { b->height = o->cyChild == (UINT)-1 ? 0 : (int)o->cyChild; b->maxh = (int)o->cyMaxChild; b->step = (int)o->cyIntegral; } }
	if (o->fMask & RBBIM_SIZE) b->cx = (int)o->cx;
	if (o->fMask & RBBIM_BACKGROUND) b->back = o->hbmBack;
	if (o->fMask & RBBIM_ID) b->id = o->wID;
	if (o->fMask & RBBIM_IDEALSIZE) b->ideal = (int)o->cxIdeal;
	if (o->fMask & RBBIM_LPARAM) b->data = o->lParam;
	if (o->fMask & RBBIM_HEADERSIZE) { b->header = (int)o->cxHeader; b->style |= 0x40000000; }
	return TRUE;
}
static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	struct rebar *t = state_of(h);
	if (!t && m != WM_NCCREATE) return DefWindowProcW(h, m, wp, lp);
	int i = (int)wp;
	#define VALID (i >= 0 && i < t->n)
	switch (m) {
	case WM_NCCREATE: if (!(t = base_new(h, sizeof *t))) return FALSE; t->drag = t->hotc = -1; t->fg = t->bg = CLR_NONE; if (!(style_of(h) & 3)) SetWindowLongPtrW(h, GWL_STYLE, (LONG_PTR)(style_of(h) | CCS_TOP)); break;
	case WM_NCDESTROY: for (i = 0; i < t->n; i++) text_free(t->v[i].text); mem_put(t->v); base_free(t); return 0;
	case WM_ERASEBKGND: { RECT r; GetClipBox((HDC)wp, &r); fill((HDC)wp, &r, t->bg == CLR_NONE || t->bg == CLR_DEFAULT ? SYS(BTNFACE) : t->bg); return 1; }
	case WM_PAINT: case WM_PRINTCLIENT: paint(t, (HDC)wp); return 0;
	case WM_SIZE:
		if (t->busy) return 0;
		if (!(style_of(h) & (CCS_NOPARENTALIGN | CCS_NORESIZE))) { RECT r, q; HWND p = GetParent(h); GetClientRect(p, &r); GetWindowRect(h, &q); if (rc_w(&q) != r.right) { t->busy = TRUE; SetWindowPos(h, NULL, 0, 0, r.right, rc_h(&q), SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE); t->busy = FALSE; } }
		layout(t, TRUE);
		return 0;
	case WM_SETFONT: t->b.font = (HFONT)wp; layout(t, TRUE); return 0;
	case WM_COMMAND: case WM_NOTIFY: case WM_DRAWITEM: case WM_MEASUREITEM: return SendMessageW(t->parent ? t->parent : GetParent(h), m, wp, lp);
	case WM_SETCURSOR: { UINT f; POINT p; GetCursorPos(&p); ScreenToClient(h, &p); if (LOWORD(lp) == HTCLIENT && (HWND)wp == h) { hit(t, p, &f); SetCursor(LoadCursorW(NULL, (LPCWSTR)(f == RBHT_GRABBER ? IDC_SIZEALL : IDC_ARROW))); return TRUE; } break; }
	case WM_LBUTTONDOWN: {
		UINT f;
		i = hit(t, pt_of(lp), &f);
		if (i < 0) return 0;
		if (f == RBHT_CHEVRON) { NMREBARCHEVRON n = { .uBand = (UINT)i, .wID = t->v[i].id, .lParam = t->v[i].data, .rc = t->v[i].r }; n.rc.left = n.rc.right - CHEV; notify(&t->b, RBN_CHEVRONPUSHED, &n); return 0; }
		if (f == RBHT_GRABBER || f == RBHT_CAPTION) { NMREBAR n = { .uBand = (UINT)i, .fStyle = t->v[i].style, .wID = t->v[i].id, .lParam = t->v[i].data }; if (notify(&t->b, RBN_BEGINDRAG, &n)) return 0; t->drag = i; t->dx = GET_X_LPARAM(lp); t->moved = FALSE; SetCapture(h); }
		return 0;
	}
	case WM_MOUSEMOVE: {
		UINT f;
		POINT p = pt_of(lp);
		if (t->drag < 0) { i = hit(t, p, &f); i = f == RBHT_CHEVRON ? i : -1; if (i != t->hotc) { t->hotc = i; InvalidateRect(h, NULL, FALSE); track_leave(h); } return 0; }
		int k = t->drag, over = hit(t, p, &f);
		if (abs(p.x - t->dx) < 3 && !t->moved && over == k) return 0;
		t->moved = TRUE;
		if (over >= 0 && t->v[over].row != t->v[k].row) {
			/* into another row: behind the band under the pointer */
			struct band b = t->v[k];
			BOOL led = b.style & RBBS_BREAK;
			if (led && k + 1 < t->n && !(t->v[k + 1].style & RBBS_BREAK)) t->v[k + 1].style |= RBBS_BREAK;
			b.style &= ~(UINT)RBBS_BREAK;
			memmove(&t->v[k], &t->v[k + 1], (SIZE_T)(t->n - k - 1) * sizeof b);
			if (over > k) over--;
			memmove(&t->v[over + 2], &t->v[over + 1], (SIZE_T)(t->n - over - 2) * sizeof b);
			t->v[over + 1] = b;
			t->drag = over + 1;
			t->v[over].cx = max(p.x - t->v[over].r.left, 0);
			notify(&t->b, RBN_LAYOUTCHANGED, NULL);
		} else if (over < 0 && p.y > t->h && !(t->v[k].style & RBBS_BREAK)) { t->v[k].style |= RBBS_BREAK; notify(&t->b, RBN_LAYOUTCHANGED, NULL); }
		else if (k && t->v[k - 1].row == t->v[k].row && !(t->v[k - 1].style & RBBS_FIXEDSIZE)) { t->v[k - 1].cx = max(p.x - t->v[k - 1].r.left, band_min(t, &t->v[k - 1])); }
		layout(t, TRUE);
		return 0;
	}
	case WM_MOUSELEAVE: if (t->hotc >= 0) { t->hotc = -1; InvalidateRect(h, NULL, FALSE); } return 0;
	case WM_LBUTTONUP: if (t->drag >= 0) { NMREBAR n = { .uBand = (UINT)t->drag, .wID = t->v[t->drag].id }; t->drag = -1; ReleaseCapture(); notify(&t->b, RBN_ENDDRAG, &n); } return 0;
	case WM_CAPTURECHANGED: t->drag = -1; return 0;
	case RB_SETBARINFO: { const REBARINFO *o = (REBARINFO *)lp; if (o->fMask & RBIM_IMAGELIST) t->il = o->himl; layout(t, TRUE); return TRUE; }
	case RB_GETBARINFO: { REBARINFO *o = (REBARINFO *)lp; o->fMask = RBIM_IMAGELIST; o->himl = t->il; return TRUE; }
	case RB_INSERTBANDW: case RB_INSERTBANDA: {
		if (t->n == t->room) { void *g = mem_grow(t->v, (SIZE_T)(t->room + 8) * sizeof *t->v); if (!g) return FALSE; t->v = g; t->room += 8; }
		if (i < 0 || i > t->n) i = t->n;
		memmove(&t->v[i + 1], &t->v[i], (SIZE_T)(t->n - i) * sizeof *t->v);
		t->v[i] = (struct band){ .fg = CLR_NONE, .bg = CLR_NONE, .image = -1 };
		t->n++;
		set(t, i, (REBARBANDINFOW *)lp, m == RB_INSERTBANDA);
		layout(t, TRUE);
		return TRUE;
	}
	case RB_SETBANDINFOW: case RB_SETBANDINFOA: if (!VALID) return FALSE; set(t, i, (REBARBANDINFOW *)lp, m == RB_SETBANDINFOA); layout(t, TRUE); return TRUE;
	case RB_GETBANDINFOW: case RB_GETBANDINFOA: {
		REBARBANDINFOW *o = (REBARBANDINFOW *)lp;
		if (!VALID) return FALSE;
		const struct band *b = &t->v[i];
		if (o->fMask & RBBIM_STYLE) o->fStyle = b->style & ~0x40000000u;
		if (o->fMask & RBBIM_COLORS) { o->clrFore = b->fg; o->clrBack = b->bg; }
		if (o->fMask & RBBIM_TEXT) text_out(b->text, o->lpText, (int)o->cch, m == RB_GETBANDINFOA);
		if (o->fMask & RBBIM_IMAGE) o->iImage = b->image;
		if (o->fMask & RBBIM_CHILD) o->hwndChild = b->c;
		if (o->fMask & RBBIM_CHILDSIZE) { o->cxMinChild = (UINT)b->minw; o->cyMinChild = (UINT)b->minh; if (b->style & RBBS_VARIABLEHEIGHT) { o->cyChild = (UINT)b->height; o->cyMaxChild = (UINT)b->maxh; o->cyIntegral = (UINT)b->step; } }
		if (o->fMask & RBBIM_SIZE) o->cx = (UINT)rc_w(&b->r);
		if (o->fMask & RBBIM_ID) o->wID = b->id;
		if (o->fMask & RBBIM_IDEALSIZE) o->cxIdeal = (UINT)b->ideal;
		if (o->fMask & RBBIM_LPARAM) o->lParam = b->data;
		if (o->fMask & RBBIM_HEADERSIZE) o->cxHeader = (UINT)header(t, b);
		if (o->fMask & RBBIM_BACKGROUND) o->hbmBack = b->back;
		return TRUE;
	}
	case RB_DELETEBAND: if (!VALID) return FALSE; if (t->v[i].c) ShowWindow(t->v[i].c, SW_HIDE); text_free(t->v[i].text); memmove(&t->v[i], &t->v[i + 1], (SIZE_T)(t->n - i - 1) * sizeof *t->v); t->n--; layout(t, TRUE); return TRUE;
	case RB_SHOWBAND: if (!VALID) return FALSE; if (lp) t->v[i].style &= ~(UINT)RBBS_HIDDEN; else t->v[i].style |= RBBS_HIDDEN; layout(t, TRUE); return TRUE;
	case RB_MOVEBAND: { int k = (int)lp; if (!VALID || k < 0 || k >= t->n) return FALSE; struct band b = t->v[i]; memmove(&t->v[i], &t->v[i + 1], (SIZE_T)(t->n - i - 1) * sizeof b); memmove(&t->v[k + 1], &t->v[k], (SIZE_T)(t->n - 1 - k) * sizeof b); t->v[k] = b; layout(t, TRUE); return TRUE; }
	case RB_GETBANDCOUNT: return t->n;
	case RB_GETROWCOUNT: return t->rows;
	case RB_GETROWHEIGHT: return VALID ? rc_h(&t->v[i].r) : 0;
	case RB_GETBARHEIGHT: return t->h;
	case RB_IDTOINDEX: for (i = 0; i < t->n; i++) if (t->v[i].id == (UINT)wp) return i; return -1;
	case RB_GETRECT: if (!VALID) return FALSE; *(RECT *)lp = t->v[i].r; return TRUE;
	case RB_GETBANDBORDERS: { RECT *r = (RECT *)lp; if (VALID && r) *r = (RECT){ header(t, &t->v[i]), 2, scale(2), 2 }; return 0; }
	case RB_HITTEST: { RBHITTESTINFO *o = (RBHITTESTINFO *)lp; return o->iBand = hit(t, o->pt, &o->flags); }
	case RB_SETPARENT: { HWND o = t->parent ? t->parent : GetParent(h); t->parent = (HWND)wp; return (LRESULT)o; }
	case RB_SETBKCOLOR: { COLORREF o = t->bg; t->bg = (COLORREF)lp; InvalidateRect(h, NULL, TRUE); return o; }
	case RB_GETBKCOLOR: return t->bg;
	case RB_SETTEXTCOLOR: { COLORREF o = t->fg; t->fg = (COLORREF)lp; InvalidateRect(h, NULL, TRUE); return o; }
	case RB_GETTEXTCOLOR: return t->fg;
	case RB_SIZETORECT: { const RECT *r = (RECT *)lp; SetWindowPos(h, NULL, r->left, r->top, rc_w(r), rc_h(r), SWP_NOZORDER | SWP_NOACTIVATE); return TRUE; }
	case RB_MINIMIZEBAND: if (VALID) { t->v[i].cx = band_min(t, &t->v[i]); layout(t, TRUE); } return 0;
	case RB_MAXIMIZEBAND: if (VALID) { RECT r; GetClientRect(h, &r); t->v[i].cx = lp && t->v[i].ideal ? t->v[i].ideal + header(t, &t->v[i]) + scale(2) : r.right; layout(t, TRUE); } return 0;
	case RB_BEGINDRAG: case RB_ENDDRAG: case RB_DRAGMOVE: case RB_SETPALETTE: case RB_GETPALETTE: case RB_GETTOOLTIPS: case RB_SETTOOLTIPS: return 0;
	}
	return base_proc(&t->b, h, m, wp, lp);
}
void rebar_init(void) { cc_class(REBARCLASSNAMEW, proc, CS_DBLCLKS, 0); }
