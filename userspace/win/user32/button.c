/* SPDX-License-Identifier: EUPL-1.2 */
/* button.c: buttons, check boxes, radio buttons, group boxes; and the control that only shows something (Static) */
#include "user.h"
#include "names.h"

#ifndef BST_HOT
#define BST_HOT 0x0200
#endif
struct button { UINT state; HFONT font; HANDLE image; UINT imagetype; BOOL mouse, key, noclick; };

static UINT kind(const struct wnd *w) { return w->style & BS_TYPEMASK; }
static BOOL is_push(const struct wnd *w) { UINT k = kind(w); return k == BS_PUSHBUTTON || k == BS_DEFPUSHBUTTON || k == BS_USERBUTTON || k == BS_OWNERDRAW || k >= 12; }
static BOOL is_radio(const struct wnd *w) { return kind(w) == BS_RADIOBUTTON || kind(w) == BS_AUTORADIOBUTTON; }

static void tell(struct wnd *w, UINT code) { if (w->parent) SendMessageW(w->parent->h, WM_COMMAND, MAKEWPARAM(w->id, code), (LPARAM)w->h); }

static UINT text_format(const struct wnd *w, BOOL push)
{
	UINT f = w->style & BS_MULTILINE ? DT_WORDBREAK : DT_SINGLELINE;
	switch (w->style & BS_CENTER) {
	case BS_LEFT: break;
	case BS_RIGHT: f |= DT_RIGHT; break;
	case BS_CENTER: f |= DT_CENTER; break;
	default: if (push) f |= DT_CENTER;
	}
	switch (w->style & BS_VCENTER) {
	case BS_TOP: break;
	case BS_BOTTOM: f |= DT_BOTTOM; break;
	default: f |= DT_VCENTER;
	}
	return f;
}

/* text or picture in a rectangle, as the style says; r becomes the room it takes */
static void content(struct wnd *w, struct button *b, HDC dc, RECT *r, BOOL push, BOOL drawit)
{
	BOOL off = (w->style & WS_DISABLED) != 0;
	int cx, cy;
	if (w->style & (BS_ICON | BS_BITMAP) && b->image) {
		BITMAP i;
		if (b->imagetype == IMAGE_ICON) { const struct icon *k = icon_get(b->image); cx = k ? k->w : 0; cy = k ? k->h : 0; } else { if (!GetObjectW(b->image, sizeof i, &i)) return; cx = i.bmWidth; cy = i.bmHeight; }
		UINT f = text_format(w, push);
		int x = f & DT_CENTER ? (r->left + r->right - cx) / 2 : f & DT_RIGHT ? r->right - cx : r->left, y = f & DT_VCENTER ? (r->top + r->bottom - cy) / 2 : f & DT_BOTTOM ? r->bottom - cy : r->top;
		if (drawit) DrawStateW(dc, NULL, NULL, (LPARAM)b->image, 0, x, y, cx, cy, (b->imagetype == IMAGE_ICON ? DST_ICON : DST_BITMAP) | (off ? DSS_DISABLED : 0));
		*r = (RECT){ x, y, x + cx, y + cy };
		return;
	}
	if (!w->text) { r->right = r->left; return; }
	UINT f = text_format(w, push);
	RECT q = { 0, 0, max(rc_w(r), 1), 0 };
	DrawTextW(dc, w->text, -1, &q, (f & ~(UINT)(DT_VCENTER | DT_BOTTOM | DT_CENTER | DT_RIGHT)) | DT_CALCRECT);
	cx = q.right;
	cy = q.bottom;
	int x = f & DT_CENTER ? (r->left + r->right - cx) / 2 : f & DT_RIGHT ? r->right - cx : r->left, y = f & DT_VCENTER ? (r->top + r->bottom - cy) / 2 : f & DT_BOTTOM ? r->bottom - cy : r->top;
	if (x < r->left) x = r->left;
	RECT t = { x, y, x + cx, y + cy };
	if (drawit) {
		SetBkMode(dc, TRANSPARENT);
		if (off) SetTextColor(dc, RGB(131, 131, 131));
		DrawTextW(dc, w->text, -1, &t, (f & ~(UINT)(DT_VCENTER | DT_BOTTOM | DT_RIGHT)) | DT_NOCLIP);
	}
	*r = t;
}

static void paint(struct wnd *w, struct button *b, HDC dc)
{
	RECT r = { 0, 0, rc_w(&w->c), rc_h(&w->c) };
	UINT k = kind(w);
	HWND h = w->h, p = HND(w->parent);
	HGDIOBJ of = b->font ? SelectObject(dc, b->font) : NULL;
	BOOL off = (w->style & WS_DISABLED) != 0, like = w->style & BS_PUSHLIKE && !is_push(w) && k != BS_GROUPBOX;
	if (k == BS_OWNERDRAW) {
		DRAWITEMSTRUCT d = { .CtlType = ODT_BUTTON, .CtlID = (UINT)w->id, .itemAction = ODA_DRAWENTIRE, .hwndItem = h, .hDC = dc, .rcItem = r,
			.itemState = (b->state & BST_PUSHED ? ODS_SELECTED : 0) | (b->state & BST_FOCUS ? ODS_FOCUS : 0) | (off ? ODS_DISABLED : 0) };
		SendMessageW(p, WM_CTLCOLORBTN, (WPARAM)dc, (LPARAM)h);
		SendMessageW(p, WM_DRAWITEM, w->id, (LPARAM)&d);
	} else if (is_push(w) || like) {
		HBRUSH back = (HBRUSH)SendMessageW(p, WM_CTLCOLORBTN, (WPARAM)dc, (LPARAM)h);
		UNUSED(back);
		UINT f = DFCS_BUTTONPUSH | (off ? DFCS_INACTIVE : 0) | (b->state & BST_PUSHED ? DFCS_PUSHED : 0) | (b->state & BST_HOT ? DFCS_HOT : 0) | (like && b->state & 3 ? DFCS_CHECKED : 0);
		draw_push(dc, &r, f, k == BS_DEFPUSHBUTTON || k == 13 || b->state & BST_FOCUS);
		SetTextColor(dc, GetSysColor(COLOR_BTNTEXT));
		RECT t = r;
		InflateRect(&t, -scale(4), -scale(2));
		content(w, b, dc, &t, TRUE, TRUE);
		if (b->state & BST_FOCUS) { t = r; InflateRect(&t, -scale(3), -scale(3)); SetTextColor(dc, 0); SetBkColor(dc, 0xffffff); DrawFocusRect(dc, &t); }
	} else if (k == BS_GROUPBOX) {
		HBRUSH back = (HBRUSH)SendMessageW(p, WM_CTLCOLORSTATIC, (WPARAM)dc, (LPARAM)h);
		TEXTMETRICW m;
		GetTextMetricsW(dc, &m);
		RECT q = r, t = { scale(9), 0, r.right - scale(9), m.tmHeight };
		q.top = m.tmHeight / 2;
		HBRUSH line = CreateSolidBrush(RGB(220, 220, 220));
		if (w->text) {
			RECT s = { 0, 0, 0, 0 };
			DrawTextW(dc, w->text, -1, &s, DT_SINGLELINE | DT_CALCRECT);
			UINT a = w->style & BS_CENTER;
			int cx = min((int)s.right, max(rc_w(&t), 0)), x = a == BS_RIGHT ? t.right - cx : a == BS_CENTER ? (t.left + t.right - cx) / 2 : t.left;
			t.left = x;
			t.right = x + cx;
			RECT gap = { t.left - scale(2), 0, t.right + scale(2), m.tmHeight };
			ExcludeClipRect(dc, gap.left, gap.top, gap.right, gap.bottom);
			FrameRect(dc, &q, line);
			SelectClipRgn(dc, NULL);
			if (back) FillRect(dc, &gap, back);
			SetBkMode(dc, TRANSPARENT);
			if (off) SetTextColor(dc, RGB(131, 131, 131));
			DrawTextW(dc, w->text, -1, &t, DT_SINGLELINE);
		} else FrameRect(dc, &q, line);
		DeleteObject(line);
	} else {
		HBRUSH back = (HBRUSH)SendMessageW(p, WM_CTLCOLORSTATIC, (WPARAM)dc, (LPARAM)h);
		if (back) FillRect(dc, &r, back);
		int s = scale(13);
		BOOL right = (w->style & BS_LEFTTEXT) != 0;
		TEXTMETRICW m;
		GetTextMetricsW(dc, &m);
		RECT q = { right ? r.right - s : 0, 0, 0, 0 }, t = r;
		UINT v = w->style & BS_VCENTER;
		q.top = v == BS_TOP ? max((m.tmHeight - s) / 2, 0) : v == BS_BOTTOM ? r.bottom - max((m.tmHeight + s) / 2, s) : (r.bottom - s) / 2;
		q.right = q.left + s;
		q.bottom = q.top + s;
		draw_mark(dc, &q, (is_radio(w) ? DFCS_BUTTONRADIO : (b->state & 3) == BST_INDETERMINATE ? DFCS_BUTTON3STATE | DFCS_CHECKED : DFCS_BUTTONCHECK) | (b->state & 3 ? DFCS_CHECKED : 0) | (off ? DFCS_INACTIVE : 0) | (b->state & BST_PUSHED ? DFCS_PUSHED : 0) | (b->state & BST_HOT ? DFCS_HOT : 0));
		if (right) t.right = q.left - scale(4); else t.left = q.right + scale(4);
		content(w, b, dc, &t, FALSE, TRUE);
		if (b->state & BST_FOCUS && w->text) { InflateRect(&t, scale(1), 0); rc_and(&t, &t, &r); SetTextColor(dc, 0); SetBkColor(dc, 0xffffff); DrawFocusRect(dc, &t); }
	}
	if (of && wnd_peek(h)) SelectObject(dc, of);
}

static void again(struct wnd *w, struct button *b)
{
	/* an owner-drawn one hears what has changed; the others are painted at once: a click has to be seen */
	if (!wnd_visible(w)) return;
	if (kind(w) == BS_OWNERDRAW || w->update) { InvalidateRect(w->h, NULL, kind(w) == BS_GROUPBOX); return; }
	caret_hide();
	HDC dc = GetDC(w->h);
	if (dc) { paint(w, b, dc); ReleaseDC(w->h, dc); }
	caret_show();
}
static void set_state(struct wnd *w, struct button *b, UINT bit, BOOL on)
{
	UINT s = on ? b->state | bit : b->state & ~bit;
	if (s == b->state) return;
	b->state = s;
	again(w, b);
}
static void set_check(struct wnd *w, struct button *b, UINT v)
{
	UINT k = kind(w);
	if (v > 2 || (v == 2 && k != BS_3STATE && k != BS_AUTO3STATE)) v = 1;
	if (is_push(w) || k == BS_GROUPBOX) return;
	/* the marked radio button is the one Tab reaches */
	if (is_radio(w)) { if (v) w->style |= WS_TABSTOP; else w->style &= ~(DWORD)WS_TABSTOP; }
	if ((b->state & 3) == v) return;
	b->state = (b->state & ~3u) | v;
	again(w, b);
}

static void clicked(struct wnd *w, struct button *b)
{
	HWND h = w->h;
	switch (kind(w)) {
	case BS_AUTOCHECKBOX: set_check(w, b, !(b->state & 3)); break;
	case BS_AUTO3STATE: set_check(w, b, ((b->state & 3) + 1) % 3); break;
	case BS_AUTORADIOBUTTON: {
		HWND p = GetParent(h), n = h;
		for (int i = 0; i < 1000; i++) {
			n = GetNextDlgGroupItem(p, n, FALSE);
			struct wnd *o = wnd_peek(n);
			if (!o || o == w) break;
			if (SendMessageW(n, WM_GETDLGCODE, 0, 0) & DLGC_RADIOBUTTON && (o->style & BS_TYPEMASK) == BS_AUTORADIOBUTTON) SendMessageW(n, BM_SETCHECK, 0, 0);
		}
		set_check(w, b, 1);
		break;
	}
	}
	if (wnd_peek(h)) tell(w, BN_CLICKED);
}

static LRESULT CALLBACK button_proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	struct wnd *w = wnd_peek(h);
	if (!w) return 0;
	struct button *b = w->ctl;
	if (!b && m != WM_NCCREATE) return DefWindowProcW(h, m, wp, lp);
	UINT k = kind(w);
	switch (m) {
	case WM_NCCREATE:
		w->ctl = mem_get(sizeof *b);
		if (k == BS_USERBUTTON) w->style = (w->style & ~(DWORD)BS_TYPEMASK) | BS_PUSHBUTTON;
		break;
	case WM_NCDESTROY: w->ctl = NULL; mem_put(b); return 0;
	case WM_GETDLGCODE:
		if (is_push(w)) return DLGC_BUTTON | (k == BS_DEFPUSHBUTTON || k == 13 ? DLGC_DEFPUSHBUTTON : k == BS_OWNERDRAW ? 0 : DLGC_UNDEFPUSHBUTTON);
		return k == BS_GROUPBOX ? DLGC_STATIC : is_radio(w) ? DLGC_BUTTON | DLGC_RADIOBUTTON : DLGC_BUTTON;
	case WM_NCHITTEST: return k == BS_GROUPBOX ? HTTRANSPARENT : DefWindowProcW(h, m, wp, lp);
	case WM_ERASEBKGND: return 1;
	case WM_PAINT: case WM_PRINTCLIENT: {
		PAINTSTRUCT p;
		HDC dc = wp ? (HDC)wp : BeginPaint(h, &p);
		if (dc) paint(w, b, dc);
		if (!wp) EndPaint(h, &p);
		return 0;
	}
	case WM_ENABLE: InvalidateRect(h, NULL, FALSE); return 0;
	case WM_SETFONT: b->font = (HFONT)wp; if (lp) InvalidateRect(h, NULL, FALSE); return 0;
	case WM_GETFONT: return (LRESULT)b->font;
	case WM_SETTEXT: { LRESULT r = DefWindowProcW(h, m, wp, lp); InvalidateRect(h, NULL, FALSE); if (k == BS_GROUPBOX && w->parent) { RECT q = w->r; TEXTMETRICW t = { .tmHeight = scale(16) }; q.bottom = q.top + t.tmHeight; InvalidateRect(w->parent->h, &q, TRUE); } return r; }
	case WM_SETFOCUS:
		b->state |= BST_FOCUS;
		InvalidateRect(h, NULL, FALSE);
		if (w->style & BS_NOTIFY) tell(w, BN_SETFOCUS);
		return 0;
	case WM_KILLFOCUS:
		b->state &= ~(UINT)BST_FOCUS;
		if (b->key) { b->key = FALSE; b->state &= ~(UINT)BST_PUSHED; }
		InvalidateRect(h, NULL, FALSE);
		if (w->style & BS_NOTIFY) tell(w, BN_KILLFOCUS);
		return 0;
	case WM_MOUSEMOVE:
		if (b->mouse) { RECT r = { 0, 0, rc_w(&w->c), rc_h(&w->c) }; set_state(w, b, BST_PUSHED, rc_has(&r, (POINT){ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) })); }
		else if (!(b->state & BST_HOT) && k != BS_GROUPBOX) { TRACKMOUSEEVENT t = { sizeof t, TME_LEAVE, h, 0 }; if (TrackMouseEvent(&t)) set_state(w, b, BST_HOT, TRUE); }
		return 0;
	case WM_MOUSELEAVE: set_state(w, b, BST_HOT, FALSE); return 0;
	case WM_LBUTTONDBLCLK: if (w->style & BS_NOTIFY || k == BS_RADIOBUTTON || k == BS_OWNERDRAW) { tell(w, BN_DOUBLECLICKED); return 0; }     /* fall through */
	case WM_LBUTTONDOWN:
		if (k == BS_GROUPBOX) return 0;
		b->mouse = TRUE;
		set_capture(w, 0);
		if (w->q->in->focus != w) SetFocus(h);
		if (!wnd_peek(h)) return 0;
		set_state(w, b, BST_PUSHED, TRUE);
		return 0;
	case WM_LBUTTONUP: {
		if (!b->mouse) return 0;
		BOOL in = (b->state & BST_PUSHED) != 0;
		b->mouse = FALSE;
		set_state(w, b, BST_PUSHED, FALSE);
		if (w->q->in->capture == w) set_capture(NULL, 0);
		if (in && wnd_peek(h)) clicked(w, b);
		return 0;
	}
	case WM_CAPTURECHANGED: if (b->mouse) { b->mouse = FALSE; set_state(w, b, BST_PUSHED, FALSE); } return 0;
	case WM_KEYDOWN: if (wp == VK_SPACE && k != BS_GROUPBOX) { b->key = TRUE; set_state(w, b, BST_PUSHED, TRUE); return 0; } if (b->key && wp == VK_ESCAPE) { b->key = FALSE; set_state(w, b, BST_PUSHED, FALSE); return 0; } break;
	case WM_KEYUP: if (wp == VK_SPACE && b->key) { b->key = FALSE; set_state(w, b, BST_PUSHED, FALSE); clicked(w, b); return 0; } break;
	case WM_CHAR: return 0;
	case BM_CLICK: if (w->style & WS_DISABLED) return 0; set_state(w, b, BST_PUSHED, TRUE); set_state(w, b, BST_PUSHED, FALSE); clicked(w, b); return 0;
	case BM_GETCHECK: return b->state & 3;
	case BM_SETCHECK: set_check(w, b, (UINT)wp); return 0;
	case BM_GETSTATE: return b->state;
	case BM_SETSTATE: set_state(w, b, BST_PUSHED, wp != 0); return 0;
	case BM_SETSTYLE:
		w->style = (w->style & ~(DWORD)0xffff) | (wp & 0xffff);
		if (lp) InvalidateRect(h, NULL, FALSE);
		return 0;
	case BM_GETIMAGE: return wp == b->imagetype ? (LRESULT)b->image : 0;
	case BM_SETIMAGE: { HANDLE o = b->image; b->image = (HANDLE)lp; b->imagetype = (UINT)wp; InvalidateRect(h, NULL, FALSE); return (LRESULT)o; }
	case BM_SETDONTCLICK: b->noclick = wp != 0; return 0;
	case 0x1601: {                                          /* BCM_GETIDEALSIZE */
		SIZE *z = (SIZE *)lp;
		HDC dc = CreateCompatibleDC(NULL);
		HGDIOBJ o = SelectObject(dc, b->font ? b->font : GetStockObject(SYSTEM_FONT));
		RECT r = { 0, 0, 0, 0 };
		if (w->text) DrawTextW(dc, w->text, -1, &r, DT_CALCRECT | DT_SINGLELINE);
		SelectObject(dc, o);
		DeleteDC(dc);
		*z = (SIZE){ r.right + (is_push(w) ? scale(18) : scale(17)), r.bottom + (is_push(w) ? scale(8) : 0) };
		return TRUE;
	}
	}
	return DefWindowProcW(h, m, wp, lp);
}

/* ---- Static ------------------------------------------------------------------------------------------------------------------ */

struct statik { HFONT font; HANDLE image; BOOL own; };

static void static_image(struct wnd *w, struct statik *s, HANDLE i, BOOL own)
{
	UINT t = w->style & SS_TYPEMASK;
	if (s->own && s->image) { if (t == SS_ICON) DestroyIcon(s->image); else if (t == SS_BITMAP) DeleteObject(s->image); }
	s->image = i;
	s->own = own;
	if (!i) return;
	int cx = 0, cy = 0;
	if (t == SS_ICON) { const struct icon *k = icon_get(i); if (k) { cx = k->w; cy = k->h; } }
	else if (t == SS_BITMAP) { BITMAP b; if (GetObjectW(i, sizeof b, &b)) { cx = b.bmWidth; cy = b.bmHeight; } }
	/* the control takes the size of its picture unless it is told not to */
	if (cx && !(w->style & (SS_CENTERIMAGE | SS_REALSIZECONTROL)) && (t == SS_BITMAP || t == SS_ICON)) {
		cx += rc_w(&w->r) - rc_w(&w->c);
		cy += rc_h(&w->r) - rc_h(&w->c);
		if (cx != rc_w(&w->r) || cy != rc_h(&w->r)) SetWindowPos(w->h, NULL, 0, 0, cx, cy, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
	}
}

static void static_paint(struct wnd *w, struct statik *s, HDC dc)
{
	RECT r = { 0, 0, rc_w(&w->c), rc_h(&w->c) };
	UINT t = w->style & SS_TYPEMASK;
	HWND p = HND(w->parent);
	HGDIOBJ of = s->font ? SelectObject(dc, s->font) : NULL;
	HBRUSH b = t == SS_OWNERDRAW ? NULL : (HBRUSH)SendMessageW(p, WM_CTLCOLORSTATIC, (WPARAM)dc, (LPARAM)w->h);
	static const BYTE colour[6] = { COLOR_3DDKSHADOW, COLOR_3DSHADOW, COLOR_WINDOW, COLOR_3DDKSHADOW, COLOR_3DSHADOW, COLOR_WINDOW };
	switch (t) {
	case SS_BLACKRECT: case SS_GRAYRECT: case SS_WHITERECT: FillRect(dc, &r, GetSysColorBrush(colour[t - SS_BLACKRECT])); break;
	case SS_BLACKFRAME: case SS_GRAYFRAME: case SS_WHITEFRAME: FrameRect(dc, &r, GetSysColorBrush(colour[t - SS_BLACKRECT])); break;
	case SS_ETCHEDHORZ: DrawEdge(dc, &r, EDGE_ETCHED, BF_TOP); break;
	case SS_ETCHEDVERT: DrawEdge(dc, &r, EDGE_ETCHED, BF_LEFT); break;
	case SS_ETCHEDFRAME: DrawEdge(dc, &r, EDGE_ETCHED, BF_RECT); break;
	case SS_OWNERDRAW: {
		DRAWITEMSTRUCT d = { .CtlType = ODT_STATIC, .CtlID = (UINT)w->id, .itemAction = ODA_DRAWENTIRE, .itemState = w->style & WS_DISABLED ? ODS_DISABLED : 0, .hwndItem = w->h, .hDC = dc, .rcItem = r };
		SendMessageW(p, WM_CTLCOLORSTATIC, (WPARAM)dc, (LPARAM)w->h);
		SendMessageW(p, WM_DRAWITEM, w->id, (LPARAM)&d);
		break;
	}
	case SS_ICON: {
		const struct icon *k = s->image ? icon_get(s->image) : NULL;
		if (b) FillRect(dc, &r, b);
		if (!k) break;
		BOOL fit = w->style & SS_REALSIZECONTROL;
		int cx = fit ? r.right : k->w, cy = fit ? r.bottom : k->h, x = w->style & SS_CENTERIMAGE ? (r.right - cx) / 2 : 0, y = w->style & SS_CENTERIMAGE ? (r.bottom - cy) / 2 : 0;
		DrawIconEx(dc, x, y, s->image, cx, cy, 0, NULL, DI_NORMAL);
		break;
	}
	case SS_BITMAP: {
		BITMAP i;
		if (b) FillRect(dc, &r, b);
		if (!s->image || !GetObjectW(s->image, sizeof i, &i)) break;
		HDC m = CreateCompatibleDC(dc);
		HGDIOBJ o = SelectObject(m, s->image);
		int x = w->style & SS_CENTERIMAGE ? (r.right - i.bmWidth) / 2 : 0, y = w->style & SS_CENTERIMAGE ? (r.bottom - i.bmHeight) / 2 : 0;
		if (w->style & SS_REALSIZECONTROL) StretchBlt(dc, 0, 0, r.right, r.bottom, m, 0, 0, i.bmWidth, i.bmHeight, SRCCOPY); else BitBlt(dc, x, y, i.bmWidth, i.bmHeight, m, 0, 0, SRCCOPY);
		SelectObject(m, o);
		DeleteDC(m);
		break;
	}
	case SS_ENHMETAFILE: if (b) FillRect(dc, &r, b); if (s->image) PlayEnhMetaFile(dc, s->image, &r); break;
	default: {
		if (b) FillRect(dc, &r, b);
		if (!w->text) break;
		UINT f = DT_EXPANDTABS | (w->style & SS_NOPREFIX ? DT_NOPREFIX : 0) | (w->style & SS_EDITCONTROL ? DT_EDITCONTROL : 0);
		switch (t) {
		case SS_CENTER: f |= DT_CENTER | DT_WORDBREAK; break;
		case SS_RIGHT: f |= DT_RIGHT | DT_WORDBREAK; break;
		case SS_SIMPLE: f |= DT_SINGLELINE; break;
		case SS_LEFTNOWORDWRAP: break;
		default: f |= DT_WORDBREAK;
		}
		switch (w->style & SS_ELLIPSISMASK) {
		case SS_ENDELLIPSIS: f = (f & ~(UINT)DT_WORDBREAK) | DT_END_ELLIPSIS | DT_SINGLELINE; break;
		case SS_PATHELLIPSIS: f = (f & ~(UINT)DT_WORDBREAK) | DT_PATH_ELLIPSIS | DT_SINGLELINE; break;
		case SS_WORDELLIPSIS: f = (f & ~(UINT)DT_WORDBREAK) | DT_WORD_ELLIPSIS | DT_SINGLELINE; break;
		}
		if (w->style & SS_CENTERIMAGE) {
			/* one line in the middle */
			if (!wcschr(w->text, '\n')) f = (f & ~(UINT)DT_WORDBREAK) | DT_SINGLELINE | DT_VCENTER;
		}
		if (w->style & WS_DISABLED) SetTextColor(dc, GetSysColor(COLOR_GRAYTEXT));
		SetBkMode(dc, TRANSPARENT);
		DrawTextW(dc, w->text, -1, &r, f);
	}
	}
	if (of) SelectObject(dc, of);
}

static LRESULT CALLBACK static_proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	struct wnd *w = wnd_peek(h);
	if (!w) return 0;
	struct statik *s = w->ctl;
	UINT t = w->style & SS_TYPEMASK;
	if (!s && m != WM_NCCREATE) return DefWindowProcW(h, m, wp, lp);
	switch (m) {
	case WM_NCCREATE:
		w->ctl = mem_get(sizeof *s);
		if (w->style & SS_SUNKEN) w->ex |= WS_EX_STATICEDGE;
		if (t == SS_ICON || t == SS_BITMAP) return TRUE;        /* the name is that of the picture */
		break;
	case WM_CREATE: {
		const CREATESTRUCTW *c = (CREATESTRUCTW *)lp;
		const WCHAR *n = c->lpszName;
		if (!n || (t != SS_ICON && t != SS_BITMAP) || !*n) return 0;
		if (*(const WORD *)n == 0xffff) n = MAKEINTRESOURCEW(n[1]);
		else if (*n == '#') { UINT v = 0; for (const WCHAR *q = n + 1; *q >= '0' && *q <= '9'; q++) v = v * 10 + *q - '0'; n = MAKEINTRESOURCEW(v); }
		if (t == SS_ICON) { HICON i = LoadIconW(c->hInstance, n); if (!i) i = (HICON)LoadCursorW(c->hInstance, n); static_image(w, s, i, FALSE); }
		else static_image(w, s, LoadBitmapW(c->hInstance, n), TRUE);
		return 0;
	}
	case WM_NCDESTROY: if (s->own && s->image && t == SS_BITMAP) DeleteObject(s->image); w->ctl = NULL; mem_put(s); return 0;
	case WM_ERASEBKGND: return 1;
	case WM_PAINT: case WM_PRINTCLIENT: {
		PAINTSTRUCT p;
		HDC dc = wp ? (HDC)wp : BeginPaint(h, &p);
		if (dc) static_paint(w, s, dc);
		if (!wp) EndPaint(h, &p);
		return 0;
	}
	case WM_SIZE: case WM_ENABLE: InvalidateRect(h, NULL, FALSE); return 0;
	case WM_SETFONT: s->font = (HFONT)wp; if (lp) InvalidateRect(h, NULL, FALSE); return 0;
	case WM_GETFONT: return (LRESULT)s->font;
	case WM_SETTEXT: if (t == SS_ICON || t == SS_BITMAP) return 0; { LRESULT r = DefWindowProcW(h, m, wp, lp); InvalidateRect(h, NULL, FALSE); return r; }
	case WM_NCHITTEST: return w->style & SS_NOTIFY ? HTCLIENT : HTTRANSPARENT;
	case WM_GETDLGCODE: return DLGC_STATIC;
	case WM_LBUTTONDOWN: case WM_NCLBUTTONDOWN: if (w->style & SS_NOTIFY) tell(w, STN_CLICKED); return 0;
	case WM_LBUTTONDBLCLK: case WM_NCLBUTTONDBLCLK: if (w->style & SS_NOTIFY) tell(w, STN_DBLCLK); return 0;
	case STM_GETICON: return t == SS_ICON ? (LRESULT)s->image : 0;
	case STM_GETIMAGE: return (LRESULT)s->image;
	case STM_SETICON: case STM_SETIMAGE: {
		HANDLE o = s->image, n = (HANDLE)(m == STM_SETICON ? wp : (WPARAM)lp);
		s->own = FALSE;
		static_image(w, s, n, FALSE);
		if (wnd_peek(h)) InvalidateRect(h, NULL, TRUE);
		return (LRESULT)o;
	}
	}
	return DefWindowProcW(h, m, wp, lp);
}

void buttons_register(void)
{
	class_system(L"Button", CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS | CS_PARENTDC, button_proc, 0, (HCURSOR)(ULONG_PTR)32512, NULL);
	class_system(L"Static", CS_DBLCLKS | CS_PARENTDC, static_proc, 0, (HCURSOR)(ULONG_PTR)32512, NULL);
}
