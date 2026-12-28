/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * defwnd.c: what a window does when its program leaves a message alone: frame,
 * title bar, moving and sizing, system commands, texts and icons.
 */
#include "user.h"
#include "names.h"

/* ---- parts of the frame, in window coordinates ----------------------------------------------------------------- */

static int border_of(const struct wnd *w)
{
	RECT t;
	frame_of(w->style, w->ex & ~(DWORD)(WS_EX_CLIENTEDGE | WS_EX_STATICEDGE), FALSE, &t);
	return t.left;
}
static int caption_height(const struct wnd *w) { return (w->style & WS_CAPTION) != WS_CAPTION ? 0 : metric(w->ex & WS_EX_TOOLWINDOW ? SM_CYSMCAPTION : SM_CYCAPTION); }

/* the title bar, whoever draws it */
static RECT title_area(const struct wnd *w)
{
	int b = border_of(w), h = caption_height(w);
	if (w->style & WS_MINIMIZE) return (RECT){ b, b, rc_w(&w->r) - b, max(rc_h(&w->r) - b, b) };
	return (RECT){ b, b, max(rc_w(&w->r) - b, b), b + h };
}
RECT caption_rect(struct wnd *w)
{
	if (has_frame(w) || (w->style & WS_CAPTION) != WS_CAPTION) return (RECT){ 0, 0, 0, 0 };
	return title_area(w);
}
static BOOL has_menu(const struct wnd *w) { return w->menu && !(w->style & (WS_CHILD | WS_MINIMIZE)) && !w->hidemenu; }
RECT menu_rect(struct wnd *w)
{
	if (!has_menu(w)) return (RECT){ 0, 0, 0, 0 };
	int b = border_of(w), y = b + caption_height(w), cx = max(rc_w(&w->r) - 2 * b, 0);
	return (RECT){ b, y, b + cx, y + menu_bar_height(w, cx) };
}

/* the buttons in a title bar, from the right: 0 close 1 minimize 2 maximize/restore 4 help. FALSE = it has none */
static BOOL caption_button(const struct wnd *w, int which, RECT *o)
{
	RECT t = title_area(w);
	int n = 0;
	BOOL tool = (w->ex & WS_EX_TOOLWINDOW) != 0, boxes = !tool && w->style & (WS_MINIMIZEBOX | WS_MAXIMIZEBOX);
	if (!(w->style & WS_SYSMENU)) return FALSE;
	switch (which) {
	case 0: n = 0; break;
	case 2: if (!boxes) return FALSE; n = 1; break;
	case 1: if (!boxes) return FALSE; n = 2; break;
	case 4: if (boxes || !(w->ex & WS_EX_CONTEXTHELP)) return FALSE; n = 1; break;
	default: return FALSE;
	}
	int cx = tool ? rc_h(&t) : MulDiv(rc_h(&t), 3, 2);
	*o = (RECT){ t.right - (n + 1) * cx, t.top, t.right - n * cx, t.bottom - 1 };
	return o->left >= t.left;
}
static HICON small_icon(struct wnd *w)
{
	HICON i = w->iconsm ? w->iconsm : w->icon ? w->icon : w->cls->iconsm ? w->cls->iconsm : w->cls->icon;
	if (!i && !(w->ex & WS_EX_DLGMODALFRAME)) i = LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
	return i;
}
static BOOL icon_place(struct wnd *w, RECT *o)
{
	RECT t = title_area(w);
	int s = metric(SM_CXSMICON);
	if (!(w->style & WS_SYSMENU) || w->ex & WS_EX_TOOLWINDOW || !small_icon(w)) return FALSE;
	*o = (RECT){ t.left + 2, t.top + (rc_h(&t) - s) / 2, t.left + 2 + s, t.top + (rc_h(&t) - s) / 2 + s };
	return TRUE;
}

static void fill(HDC dc, const RECT *r, COLORREF c) { COLORREF o = SetBkColor(dc, c); ExtTextOutW(dc, 0, 0, ETO_OPAQUE, r, NULL, 0, NULL); SetBkColor(dc, o); }
static void ring(HDC dc, RECT *r, int n, COLORREF c)
{
	/* n lines around, inwards */
	RECT q[4] = { { r->left, r->top, r->right, r->top + n }, { r->left, r->bottom - n, r->right, r->bottom }, { r->left, r->top + n, r->left + n, r->bottom - n }, { r->right - n, r->top + n, r->right, r->bottom - n } };
	for (int i = 0; i < 4; i++) if (!rc_empty(&q[i])) fill(dc, &q[i], c);
	InflateRect(r, -n, -n);
}

static struct { HWND h; int hot, down; } capbtn = { NULL, -1, -1 };       /* button of a title bar under the pointer, and pressed */

static UINT button_flags(const struct wnd *w, int which)
{
	UINT f = 0;
	if (capbtn.h == w->h && capbtn.down == which && capbtn.hot == which) f |= DFCS_PUSHED;
	else if (capbtn.h == w->h && capbtn.hot == which && capbtn.down < 0) f |= DFCS_HOT;
	if ((which == 1 && !(w->style & WS_MINIMIZEBOX)) || (which == 2 && !(w->style & WS_MAXIMIZEBOX)) || (!which && w->cls->style & CS_NOCLOSE)) f = DFCS_INACTIVE;
	if (!which && w->sysmenu) { UINT s = GetMenuState(w->sysmenu, SC_CLOSE, MF_BYCOMMAND); if (s != (UINT)-1 && s & (MF_GRAYED | MF_DISABLED)) f = DFCS_INACTIVE; }
	return f;
}
static void buttons_paint(struct wnd *w, HDC dc)
{
	static const BYTE list[4] = { 0, 2, 1, 4 };
	for (int i = 0; i < 4; i++) {
		RECT r;
		int k = list[i];
		if (!caption_button(w, k, &r)) continue;
		draw_caption_button(dc, &r, k == 2 && w->style & WS_MAXIMIZE ? 3 : k == 1 && w->style & WS_MINIMIZE ? 3 : k, button_flags(w, k));
	}
}

void frame_paint(struct wnd *w)
{
	if (!wnd_visible(w)) return;
	RECT r = { 0, 0, rc_w(&w->r), rc_h(&w->r) }, c = rc_move(w->c, -w->r.left, -w->r.top);
	BOOL desk = has_frame(w), active = w->style & WS_CHILD ? w->activecap || !(w->style & WS_CAPTION) : w->activecap;
	if (!memcmp(&r, &c, sizeof r)) return;                  /* no frame at all */
	caret_hide();
	HDC dc = dc_get(w, NULL, DCX_WINDOW | DCX_CACHE | DCX_CLIPSIBLINGS);
	if (!dc) return;
	ExcludeClipRect(dc, c.left, c.top, c.right, c.bottom);
	int b = border_of(w);
	RECT t = title_area(w), m = menu_rect(w);
	if (desk) r = (RECT){ b, b + caption_height(w), r.right - b, r.bottom - b };
	else {
		COLORREF line = active ? RGB(112, 112, 112) : RGB(170, 170, 170), face = RGB(255, 255, 255);
		if (w->style & WS_THICKFRAME || (w->style & WS_CAPTION) == WS_CAPTION) {
			if (b) { ring(dc, &r, 1, line); if (b > 1) ring(dc, &r, b - 1, face); }
			if (!rc_empty(&t)) {
				RECT q = t, i;
				if (w->style & WS_MINIMIZE) r = t; else r.top = t.bottom;
				fill(dc, &q, face);
				if (icon_place(w, &i)) { DrawIconEx(dc, i.left, i.top, small_icon(w), rc_w(&i), rc_h(&i), 0, NULL, DI_NORMAL); q.left = i.right + 2; }
				static const BYTE list[3] = { 1, 2, 4 };
				RECT k;
				if (caption_button(w, 0, &k)) q.right = min(q.right, k.left);
				for (int j = 0; j < 3; j++) if (caption_button(w, list[j], &k)) q.right = min(q.right, k.left);
				q.left += 4;
				if (w->text && q.right > q.left) {
					HGDIOBJ o = SelectObject(dc, gui_font(w->ex & WS_EX_TOOLWINDOW ? 2 : 1));
					SetBkMode(dc, TRANSPARENT);
					SetTextColor(dc, active ? RGB(0, 0, 0) : RGB(153, 153, 153));
					DrawTextW(dc, w->text, -1, &q, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
					SelectObject(dc, o);
				}
				buttons_paint(w, dc);
			}
		} else if (w->style & WS_DLGFRAME || w->ex & WS_EX_DLGMODALFRAME) { RECT q = r; DrawEdge(dc, &q, EDGE_RAISED, BF_RECT); InflateRect(&r, -2, -2); if (b > 2) ring(dc, &r, b - 2, GetSysColor(COLOR_3DFACE)); }
		else if (w->style & WS_BORDER) ring(dc, &r, b, GetSysColor(COLOR_WINDOWFRAME));
	}
	if (w->style & WS_MINIMIZE) { dc_release(dc); caret_show(); return; }
	if (!rc_empty(&m)) { menu_bar_paint(w, dc, &m); r.top = m.bottom; }
	if (w->ex & WS_EX_CLIENTEDGE) {
		/* flat: one line of grey, blue while it has the focus, and one of the background */
		BOOL focus = w->q->in->focus == w && w->ctl;
		ring(dc, &r, 1, w->style & WS_DISABLED ? RGB(204, 204, 204) : focus ? RGB(0, 120, 215) : RGB(122, 122, 122));
		int e = metric(SM_CXEDGE) - 1;
		if (e > 0) ring(dc, &r, e, GetSysColor(w->style & WS_DISABLED ? COLOR_3DFACE : COLOR_WINDOW));
	}
	if (w->ex & WS_EX_STATICEDGE && !(w->style & (WS_CAPTION | WS_THICKFRAME))) { DrawEdge(dc, &r, BDR_SUNKENOUTER, BF_RECT | BF_ADJUST); }
	if (w->sb) {
		RECT v = scroll_rect(w, SB_VERT), h = scroll_rect(w, SB_HORZ);
		if (w->style & WS_VSCROLL && !rc_empty(&v)) scroll_paint(w, dc, SB_VERT);
		if (w->style & WS_HSCROLL && !rc_empty(&h)) scroll_paint(w, dc, SB_HORZ);
		if (!rc_empty(&v) && !rc_empty(&h) && (w->style & (WS_VSCROLL | WS_HSCROLL)) == (WS_VSCROLL | WS_HSCROLL)) { RECT q = { v.left, h.top, v.right, h.bottom }; fill(dc, &q, GetSysColor(COLOR_3DFACE)); }
	}
	dc_release(dc);
	caret_show();
}

/* ---- the client area ---------------------------------------------------------------------------------------------------------- */

static void client_of(struct wnd *w, RECT *r)
{
	RECT t;
	if (w->style & WS_MINIMIZE) { r->right = r->left; r->bottom = r->top; return; }
	frame_of(w->style, w->ex & ~(DWORD)(WS_EX_CLIENTEDGE | WS_EX_STATICEDGE), FALSE, &t);
	r->left += t.left; r->top += t.top; r->right -= t.right; r->bottom -= t.bottom;
	if (has_menu(w)) r->top += menu_bar_height(w, max(r->right - r->left, 0));
	int e = (w->ex & WS_EX_CLIENTEDGE ? metric(SM_CXEDGE) : 0) + (w->ex & WS_EX_STATICEDGE && !(w->style & (WS_CAPTION | WS_THICKFRAME)) ? metric(SM_CXBORDER) : 0);
	if (rc_w(r) >= 2 * e && rc_h(r) >= 2 * e) InflateRect(r, -e, -e);
	int sx = metric(SM_CXVSCROLL), sy = metric(SM_CYHSCROLL);
	if (w->style & WS_VSCROLL && rc_w(r) >= sx) { if (w->ex & WS_EX_LEFTSCROLLBAR) r->left += sx; else r->right -= sx; }
	if (w->style & WS_HSCROLL && rc_h(r) > sy) r->bottom -= sy;
	if (r->right < r->left) r->right = r->left;
	if (r->bottom < r->top) r->bottom = r->top;
}

static LRESULT hit_test(struct wnd *w, POINT p)
{
	RECT r = wnd_screen(w), c = cli_screen(w), b;
	if (!rc_has(&r, p)) return HTNOWHERE;
	if (w->style & WS_MINIMIZE) return HTCAPTION;
	if (rc_has(&c, p)) return HTCLIENT;
	POINT q = { p.x - r.left, p.y - r.top };
	if (w->sb) {
		RECT v = scroll_rect(w, SB_VERT), h = scroll_rect(w, SB_HORZ);
		if (w->style & WS_VSCROLL && rc_has(&v, q)) return HTVSCROLL;
		if (w->style & WS_HSCROLL && rc_has(&h, q)) return HTHSCROLL;
		if (w->style & WS_VSCROLL && w->style & WS_HSCROLL) {
			RECT g = { v.left, h.top, v.right, h.bottom };
			if (rc_has(&g, q)) { const struct wnd *t = w; while (t->style & WS_CHILD && t->parent != desktop) t = t->parent; return t->style & WS_THICKFRAME && !(t->style & WS_MAXIMIZE) ? HTBOTTOMRIGHT : HTSIZE; }
		}
	}
	int bw = border_of(w), W = rc_w(&r), H = rc_h(&r);
	if (bw && (q.x < bw || q.y < bw || q.x >= W - bw || q.y >= H - bw)) {
		if (!(w->style & WS_THICKFRAME) || w->style & WS_MAXIMIZE) return HTBORDER;
		int k = bw + metric(SM_CXSIZE) / 2, x = q.x < bw ? -1 : q.x >= W - bw ? 1 : 0, y = q.y < bw ? -1 : q.y >= H - bw ? 1 : 0;
		if (y && !x) x = q.x < k ? -1 : q.x >= W - k ? 1 : 0;
		else if (x && !y) y = q.y < k ? -1 : q.y >= H - k ? 1 : 0;
		static const BYTE code[3][3] = { { HTTOPLEFT, HTTOP, HTTOPRIGHT }, { HTLEFT, HTBORDER, HTRIGHT }, { HTBOTTOMLEFT, HTBOTTOM, HTBOTTOMRIGHT } };
		return code[y + 1][x + 1];
	}
	RECT t = title_area(w), m = menu_rect(w);
	if (rc_has(&t, q)) {
		if (icon_place(w, &b) && q.x < b.right + 2) return HTSYSMENU;
		if (caption_button(w, 0, &b) && rc_has(&b, q)) return HTCLOSE;
		if (caption_button(w, 1, &b) && rc_has(&b, q)) return HTMINBUTTON;
		if (caption_button(w, 2, &b) && rc_has(&b, q)) return HTMAXBUTTON;
		if (caption_button(w, 4, &b) && rc_has(&b, q)) return HTHELP;
		return HTCAPTION;
	}
	if (rc_has(&m, q)) return HTMENU;
	return HTBORDER;
}

/* ---- loops of our own: the rest of the program goes on painting meanwhile --------------------------------------------------------- */

/* the next message. FALSE: the program shall end, the loop with it */
static BOOL loop_next(MSG *m)
{
	while (!peek(m, NULL, 0, 0, PM_REMOVE)) msg_loop_wait();
	if (m->message != WM_QUIT) return TRUE;
	PostQuitMessage((int)m->wParam);
	return FALSE;
}

static void press_button(struct wnd *w, int which, UINT cmd, LPARAM lp)
{
	HWND h = w->h;
	RECT b;
	if (button_flags(w, which) & DFCS_INACTIVE || !caption_button(w, which, &b)) return;
	set_capture(w, 0);
	capbtn.h = h;
	capbtn.hot = capbtn.down = which;
	redraw_frame(w);
	BOOL in = TRUE;
	MSG m;
	while (loop_next(&m)) {
		if (!wnd_peek(h) || w->q->in->capture != w) { in = FALSE; break; }
		if (m.message == WM_MOUSEMOVE) {
			RECT r = wnd_screen(w);
			POINT p = { m.pt.x - r.left, m.pt.y - r.top };
			if (rc_has(&b, p) != in) { in = !in; capbtn.hot = in ? which : -1; redraw_frame(w); }
		} else if (m.message == WM_LBUTTONUP) break;
		else if (m.message < WM_MOUSEFIRST || m.message > WM_MOUSELAST) { TranslateMessage(&m); DispatchMessageW(&m); }
		if (!wnd_peek(h)) return;
	}
	capbtn.hot = capbtn.down = -1;
	if (!wnd_peek(h)) return;
	if (w->q->in->capture == w) set_capture(NULL, 0);
	redraw_frame(w);
	if (in) send(w, WM_SYSCOMMAND, cmd, lp);
}

/* the user moves (edge 0) or sizes the window with the mouse or the arrow keys. Only for windows whose frame is ours */
static void move_size(struct wnd *w, int edge, POINT at, BOOL keys)
{
	HWND h = w->h;
	struct input *in = w->q->in;
	RECT start = w->r, r = start;
	MINMAXINFO mm = { 0 };
	if (w->style & (WS_MAXIMIZE | WS_MINIMIZE) && edge) return;
	if (w->style & WS_MAXIMIZE) return;
	if (hook_any(WH_CBT)) { RECT q = wnd_screen(w); if (hook_call(WH_CBT, HCBT_MOVESIZE, (WPARAM)h, (LPARAM)&q, FALSE)) return; }
	if (edge) minmax_info(w, &mm);
	if (keys) { RECT s = wnd_screen(w); at = (POINT){ s.left + rc_w(&s) / 2, s.top + (edge ? rc_h(&s) / 2 : metric(SM_CYCAPTION) / 2 + border_of(w)) }; SetCursorPos(at.x, at.y); }
	set_capture(w, 0);
	in->move = w;
	send(w, WM_ENTERSIZEMOVE, 0, 0);
	event_notify(EVENT_SYSTEM_MOVESIZESTART, h, OBJID_WINDOW, 0);
	MSG m;
	BOOL cancel = FALSE;
	POINT org = client_origin(w->parent);
	while (wnd_peek(h) && loop_next(&m)) {
		if (!wnd_peek(h) || in->capture != w) break;
		POINT p = m.pt;
		if (m.message == WM_LBUTTONUP || (keys && m.message == WM_LBUTTONDOWN)) break;
		if (m.message == WM_KEYDOWN || m.message == WM_SYSKEYDOWN) {
			int s = GetKeyState(VK_CONTROL) < 0 ? 1 : 10;
			if (m.wParam == VK_ESCAPE) { cancel = TRUE; break; }
			if (m.wParam == VK_RETURN) break;
			if (m.wParam < VK_LEFT || m.wParam > VK_DOWN) continue;
			POINT d = { m.wParam == VK_LEFT ? -s : m.wParam == VK_RIGHT ? s : 0, m.wParam == VK_UP ? -s : m.wParam == VK_DOWN ? s : 0 };
			if (edge == 9) edge = d.x ? (d.x < 0 ? WMSZ_LEFT : WMSZ_RIGHT) : d.y < 0 ? WMSZ_TOP : WMSZ_BOTTOM;      /* sizing by keyboard: the first key chooses the edge */
			p = (POINT){ pointer_now.x + d.x, pointer_now.y + d.y };
			SetCursorPos(p.x, p.y);
		} else if (m.message != WM_MOUSEMOVE) {
			if (m.message < WM_MOUSEFIRST || m.message > WM_MOUSELAST) DispatchMessageW(&m);
			continue;
		}
		RECT n = start;
		int dx = p.x - at.x, dy = p.y - at.y;
		if (!edge) n = rc_move(start, dx, dy);
		else {
			int cx, cy;
			if (edge == WMSZ_LEFT || edge == WMSZ_TOPLEFT || edge == WMSZ_BOTTOMLEFT) n.left += dx;
			if (edge == WMSZ_RIGHT || edge == WMSZ_TOPRIGHT || edge == WMSZ_BOTTOMRIGHT) n.right += dx;
			if (edge == WMSZ_TOP || edge == WMSZ_TOPLEFT || edge == WMSZ_TOPRIGHT) n.top += dy;
			if (edge == WMSZ_BOTTOM || edge == WMSZ_BOTTOMLEFT || edge == WMSZ_BOTTOMRIGHT) n.bottom += dy;
			cx = min(max(rc_w(&n), (int)mm.ptMinTrackSize.x), (int)mm.ptMaxTrackSize.x);
			cy = min(max(rc_h(&n), (int)mm.ptMinTrackSize.y), (int)mm.ptMaxTrackSize.y);
			if (n.left != start.left) n.left = n.right - cx; else n.right = n.left + cx;
			if (n.top != start.top) n.top = n.bottom - cy; else n.bottom = n.top + cy;
		}
		if (!memcmp(&n, &r, sizeof n)) continue;
		RECT s = rc_move(n, org.x, org.y);
		send(w, edge ? WM_SIZING : WM_MOVING, edge, (LPARAM)&s);
		if (!wnd_peek(h)) break;
		r = rc_move(s, -org.x, -org.y);
		wnd_place(w, NULL, r.left, r.top, rc_w(&r), rc_h(&r), SWP_NOZORDER | SWP_NOACTIVATE);
	}
	if (!wnd_peek(h)) return;
	in->move = NULL;
	if (in->capture == w) set_capture(NULL, 0);
	if (cancel) wnd_place(w, NULL, start.left, start.top, rc_w(&start), rc_h(&start), SWP_NOZORDER | SWP_NOACTIVATE);
	if (wnd_peek(h)) { event_notify(EVENT_SYSTEM_MOVESIZEEND, h, OBJID_WINDOW, 0); send(w, WM_EXITSIZEMOVE, 0, 0); }
}

/* ---- system commands --------------------------------------------------------------------------------------------------------------------- */

LRESULT sys_command(struct wnd *w, WPARAM wp, LPARAM lp)
{
	HWND h = w->h;
	UINT cmd = wp & 0xfff0, low = wp & 15;
	POINT p = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
	if (hook_any(WH_CBT) && hook_call(WH_CBT, HCBT_SYSCOMMAND, wp, lp, FALSE)) return 0;
	if (!wnd_peek(h)) return 0;
	/* a line of the system menu that is grey does nothing */
	if (w->sysmenu && cmd != SC_KEYMENU && cmd != SC_MOUSEMENU) { UINT s = GetMenuState(w->sysmenu, cmd, MF_BYCOMMAND); if (s != (UINT)-1 && s & (MF_GRAYED | MF_DISABLED)) return 0; }
	switch (cmd) {
	case SC_CLOSE: return send(w, WM_CLOSE, 0, 0);
	case SC_MINIMIZE: show_window(w, SW_MINIMIZE); return 0;
	case SC_MAXIMIZE: show_window(w, SW_SHOWMAXIMIZED); return 0;
	case SC_RESTORE: show_window(w, SW_RESTORE); return 0;
	case SC_MOVE: case SC_SIZE: {
		BOOL size = cmd == SC_SIZE, keys = !low;
		if (size && !(w->style & WS_THICKFRAME)) return 0;
		if (!lp) p = pointer_now;
		/* the desktop knows best how its windows are moved */
		if (is_top(w) && drv && drv->managed() && w->top->native) {
			keys_now[VK_LBUTTON] &= (BYTE)~0x80;
			w->q->in->keys[VK_LBUTTON] &= (BYTE)~0x80;
			drv->drag(w->top->native, size ? (keys ? WMSZ_BOTTOMRIGHT : (int)low) : 0, p.x, p.y);
			return 0;
		}
		move_size(w, size ? (keys ? 9 : (int)low) : 0, p, keys);
		return 0;
	}
	case SC_VSCROLL: scroll_track(w, SB_VERT, p); return 0;
	case SC_HSCROLL: scroll_track(w, SB_HORZ, p); return 0;
	case SC_MOUSEMENU: menu_bar_track(w, p, FALSE, 0); return 0;
	case SC_KEYMENU: menu_bar_track(w, p, TRUE, LOWORD(lp)); return 0;
	}
	return 0;
}

/* ---- keys the window does not want ----------------------------------------------------------------------------------------------------------- */

static struct wnd *root_of(struct wnd *w) { while (w->style & WS_CHILD && w->parent && w->parent != desktop && w->parent != msgroot) w = w->parent; return w; }

static LRESULT nc_button_down(struct wnd *w, WPARAM ht, LPARAM lp)
{
	switch (ht) {
	case HTCAPTION:
		if (!(w->style & WS_CHILD) && w->q->in->active != w) set_active(w, WA_CLICKACTIVE, TRUE);
		if (wnd_peek(w->h)) send(w, WM_SYSCOMMAND, SC_MOVE | HTCAPTION, lp);
		break;
	case HTSYSMENU: send(w, WM_SYSCOMMAND, SC_MOUSEMENU | HTSYSMENU, lp); break;
	case HTMENU: send(w, WM_SYSCOMMAND, SC_MOUSEMENU | HTMENU, lp); break;
	case HTHSCROLL: send(w, WM_SYSCOMMAND, SC_HSCROLL | HTHSCROLL, lp); break;
	case HTVSCROLL: send(w, WM_SYSCOMMAND, SC_VSCROLL | HTVSCROLL, lp); break;
	case HTMINBUTTON: press_button(w, 1, w->style & WS_MINIMIZE ? SC_RESTORE : SC_MINIMIZE, lp); break;
	case HTMAXBUTTON: press_button(w, 2, w->style & WS_MAXIMIZE ? SC_RESTORE : SC_MAXIMIZE, lp); break;
	case HTCLOSE: press_button(w, 0, SC_CLOSE, lp); break;
	case HTHELP: press_button(w, 4, SC_CONTEXTHELP, lp); break;
	case HTLEFT: case HTRIGHT: case HTTOP: case HTTOPLEFT: case HTTOPRIGHT: case HTBOTTOM: case HTBOTTOMLEFT: case HTBOTTOMRIGHT: {
		struct wnd *t = w->style & WS_THICKFRAME ? w : root_of(w);              /* the corner between two scroll bars sizes the whole window */
		send(t, WM_SYSCOMMAND, SC_SIZE | (ht - HTLEFT + WMSZ_LEFT), lp);
		break;
	}
	}
	return 0;
}

static void hot_button(struct wnd *w, WPARAM ht)
{
	int k = ht == HTCLOSE ? 0 : ht == HTMINBUTTON ? 1 : ht == HTMAXBUTTON ? 2 : ht == HTHELP ? 4 : -1;
	if (has_frame(w) || (capbtn.h == w->h ? capbtn.hot == k : k < 0) || capbtn.down >= 0) return;
	struct wnd *o = capbtn.h != w->h ? wnd_peek(capbtn.h) : NULL;
	capbtn.h = w->h;
	capbtn.hot = k;
	if (o) redraw_frame(o);
	redraw_frame(w);
	if (k >= 0) { TRACKMOUSEEVENT t = { sizeof t, TME_LEAVE | TME_NONCLIENT, w->h, 0 }; TrackMouseEvent(&t); }
}

static void set_default_cursor(struct wnd *w, int ht, UINT msg)
{
	LPCWSTR id = (LPCWSTR)IDC_ARROW;
	switch (ht) {
	case HTCLIENT: if (w->cls->cursor) SetCursor(w->cls->cursor); return;
	case HTERROR: if (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN) MessageBeep(0); break;
	case HTLEFT: case HTRIGHT: id = (LPCWSTR)IDC_SIZEWE; break;
	case HTTOP: case HTBOTTOM: id = (LPCWSTR)IDC_SIZENS; break;
	case HTTOPLEFT: case HTBOTTOMRIGHT: id = (LPCWSTR)IDC_SIZENWSE; break;
	case HTTOPRIGHT: case HTBOTTOMLEFT: id = (LPCWSTR)IDC_SIZENESW; break;
	}
	SetCursor(LoadCursorW(NULL, id));
}

static HBRUSH control_colour(HDC dc, UINT m)
{
	switch (m) {
	case WM_CTLCOLOREDIT: case WM_CTLCOLORLISTBOX: SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT)); SetBkColor(dc, GetSysColor(COLOR_WINDOW)); return GetSysColorBrush(COLOR_WINDOW);
	case WM_CTLCOLORSCROLLBAR: SetTextColor(dc, GetSysColor(COLOR_3DFACE)); SetBkColor(dc, GetSysColor(COLOR_3DHILIGHT)); return GetSysColorBrush(COLOR_SCROLLBAR);
	}
	SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
	SetBkColor(dc, GetSysColor(COLOR_3DFACE));
	return GetSysColorBrush(COLOR_3DFACE);
}

static LRESULT print(struct wnd *w, HDC dc, LPARAM f)
{
	HWND h = w->h;
	if (f & PRF_CHECKVISIBLE && !wnd_visible(w)) return 0;
	POINT o = { w->c.left - w->r.left, w->c.top - w->r.top };
	if (f & PRF_CLIENT) {
		int s = SaveDC(dc);
		if (f & PRF_NONCLIENT) OffsetViewportOrgEx(dc, o.x, o.y, NULL);
		if (f & PRF_ERASEBKGND) send(w, WM_ERASEBKGND, (WPARAM)dc, 0);
		if (wnd_peek(h)) send(w, WM_PRINTCLIENT, (WPARAM)dc, f);
		RestoreDC(dc, s);
	}
	if (f & PRF_CHILDREN && wnd_peek(h)) {
		HWND list[256];
		int n = 0;
		user_lock();
		for (const struct wnd *c = w->child; c && n < COUNT(list); c = c->next) if (c->style & WS_VISIBLE) list[n++] = c->h;
		user_unlock();
		while (n--) {
			struct wnd *c = wnd_peek(list[n]);
			if (!c) continue;
			int s = SaveDC(dc);
			OffsetViewportOrgEx(dc, c->r.left + (f & PRF_NONCLIENT ? o.x : 0), c->r.top + (f & PRF_NONCLIENT ? o.y : 0), NULL);
			IntersectClipRect(dc, 0, 0, rc_w(&c->r), rc_h(&c->r));
			send(c, WM_PRINT, (WPARAM)dc, f | PRF_NONCLIENT | PRF_ERASEBKGND);
			RestoreDC(dc, s);
		}
	}
	return 0;
}

/* ---- the procedure --------------------------------------------------------------------------------------------------------------------------------- */

static LRESULT def_proc(struct wnd *w, UINT m, WPARAM wp, LPARAM lp)
{
	HWND h = w->h;
	switch (m) {
	case WM_NCCREATE: {
		const CREATESTRUCTW *c = (CREATESTRUCTW *)lp;
		if (c && c->lpszName) { if (*(const WORD *)c->lpszName == 0xffff) { WCHAR n[12]; wsprintfW(n, L"#%u", c->lpszName[1]); wnd_text_set(w, n); } else if (*c->lpszName) wnd_text_set(w, c->lpszName); }
		return TRUE;
	}
	case WM_NCDESTROY: return 0;
	case WM_NCCALCSIZE:
		if (!lp) return 0;
		client_of(w, wp ? &((NCCALCSIZE_PARAMS *)lp)->rgrc[0] : (RECT *)lp);
		return wp ? (w->cls->style & CS_HREDRAW ? WVR_HREDRAW : 0) | (w->cls->style & CS_VREDRAW ? WVR_VREDRAW : 0) : 0;
	case WM_NCPAINT: frame_paint(w); return 0;
	case WM_NCHITTEST: return hit_test(w, (POINT){ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) });
	case WM_NCACTIVATE:
		w->activecap = wp != 0;
		if (lp != -1 && !has_frame(w)) redraw_frame(w);
		return TRUE;
	case WM_NCLBUTTONDOWN: return nc_button_down(w, wp, lp);
	case WM_NCLBUTTONDBLCLK:
		if (wp == HTCAPTION && w->style & WS_MAXIMIZEBOX) send(w, WM_SYSCOMMAND, (w->style & (WS_MAXIMIZE | WS_MINIMIZE) ? SC_RESTORE : SC_MAXIMIZE) | HTCAPTION, lp);
		else if (wp == HTCAPTION && w->style & WS_MINIMIZE) send(w, WM_SYSCOMMAND, SC_RESTORE | HTCAPTION, lp);
		else if (wp == HTSYSMENU) send(w, WM_SYSCOMMAND, SC_CLOSE | HTSYSMENU, lp);
		else if (wp == HTVSCROLL || wp == HTHSCROLL || wp == HTMINBUTTON || wp == HTMAXBUTTON || wp == HTCLOSE) nc_button_down(w, wp, lp);
		return 0;
	case WM_NCMOUSEMOVE: hot_button(w, wp); return 0;
	case WM_NCMOUSELEAVE: hot_button(w, HTNOWHERE); return 0;
	case WM_NCRBUTTONUP: if (wp == HTCAPTION || wp == HTSYSMENU || wp == HTVSCROLL || wp == HTHSCROLL) send(w, WM_CONTEXTMENU, (WPARAM)h, lp); return 0;
	case WM_RBUTTONUP: { POINT o = client_origin(w); send(w, WM_CONTEXTMENU, (WPARAM)h, MAKELPARAM(GET_X_LPARAM(lp) + o.x, GET_Y_LPARAM(lp) + o.y)); return 0; }
	case WM_XBUTTONUP: case WM_NCXBUTTONUP: if (HIWORD(wp) == XBUTTON1 || HIWORD(wp) == XBUTTON2) send(w, WM_APPCOMMAND, (WPARAM)h, MAKELPARAM(LOWORD(wp), FAPPCOMMAND_MOUSE | (HIWORD(wp) == XBUTTON1 ? APPCOMMAND_BROWSER_BACKWARD : APPCOMMAND_BROWSER_FORWARD))); return 0;
	case WM_APPCOMMAND: case WM_HELP: case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL: case WM_GESTURE:
		if (w->style & WS_CHILD && w->parent && w->parent != desktop && w->parent != msgroot) return send(w->parent, m, wp, lp);
		return m == WM_HELP;
	case WM_CONTEXTMENU:
		if (w->style & WS_CHILD && w->parent && w->parent != msgroot) return send(w->parent, m, wp, lp);
		if (lp != -1 && w->style & WS_SYSMENU) { POINT p = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) }; LRESULT ht = hit_test(w, p); if (ht == HTCAPTION || ht == HTSYSMENU) send(w, WM_POPUPSYSTEMMENU, 0, lp); }
		return 0;
	case WM_POPUPSYSTEMMENU: {
		HMENU s = system_menu(w, FALSE);
		if (!s) return 0;
		UINT c = TrackPopupMenu(s, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_LEFTBUTTON, GET_X_LPARAM(lp), GET_Y_LPARAM(lp), 0, h, NULL);
		if (c && wnd_peek(h)) PostMessageW(h, WM_SYSCOMMAND, c, lp);
		return 0;
	}
	case WM_SYSCOMMAND: return sys_command(w, wp, lp);

	case WM_WINDOWPOSCHANGING: {
		WINDOWPOS *p = (WINDOWPOS *)lp;
		if (!(p->flags & SWP_NOSIZE) && (w->style & WS_THICKFRAME || !(w->style & (WS_POPUP | WS_CHILD)))) {
			MINMAXINFO i;
			minmax_info(w, &i);
			p->cx = min(p->cx, (int)i.ptMaxTrackSize.x);
			p->cy = min(p->cy, (int)i.ptMaxTrackSize.y);
			if (!(w->style & WS_MINIMIZE)) { p->cx = max(p->cx, (int)i.ptMinTrackSize.x); p->cy = max(p->cy, (int)i.ptMinTrackSize.y); }
		}
		return 0;
	}
	case WM_WINDOWPOSCHANGED: {
		const WINDOWPOS *p = (WINDOWPOS *)lp;
		if (w->nosize) return 0;                                /* the first two come when it is shown */
		if (!(p->flags & SWP_NOCLIENTMOVE)) { send(w, WM_MOVE, 0, MAKELPARAM(w->c.left, w->c.top)); if (!wnd_peek(h)) return 0; }
		if (!(p->flags & SWP_NOCLIENTSIZE) || p->flags & SWP_STATECHANGED)
			send(w, WM_SIZE, w->style & WS_MINIMIZE ? SIZE_MINIMIZED : w->style & WS_MAXIMIZE ? SIZE_MAXIMIZED : SIZE_RESTORED, MAKELPARAM(rc_w(&w->c), rc_h(&w->c)));
		return 0;
	}
	case WM_CLOSE: DestroyWindow(h); return 0;
	case WM_QUERYOPEN: case WM_QUERYENDSESSION: case WM_POWERBROADCAST: case WM_DEVICECHANGE: return TRUE;
	case WM_SHOWWINDOW:
		if (lp && w->style & WS_POPUP && w->owner) { if (!wp && w->style & WS_VISIBLE) { w->hot = 1; ShowWindow(h, SW_HIDE); } else if (wp && w->hot) { w->hot = 0; ShowWindow(h, SW_SHOWNA); } }
		return 0;

	case WM_ACTIVATE: if (LOWORD(wp) != WA_INACTIVE && !(w->style & WS_MINIMIZE)) SetFocus(h); return 0;
	case WM_MOUSEACTIVATE:
		if (w->style & WS_CHILD && w->parent && w->parent != desktop) { LRESULT r = send(w->parent, m, wp, lp); if (r) return r; }
		return w->ex & WS_EX_NOACTIVATE ? MA_NOACTIVATE : MA_ACTIVATE;
	case WM_SETCURSOR: {
		if (w->style & WS_CHILD && w->parent && w->parent != desktop && w->parent != msgroot) { LRESULT r = send(w->parent, m, wp, lp); if (r) return r; }
		struct wnd *t = wnd_peek((HWND)wp);
		set_default_cursor(t ? t : w, (SHORT)LOWORD(lp), HIWORD(lp));
		return FALSE;
	}
	case WM_CANCELMODE:
		if (w->q->in->menu == w) EndMenu();
		if (w->q->in->capture == w) set_capture(NULL, 0);
		return 0;

	case WM_ERASEBKGND: case WM_ICONERASEBKGND: {
		HBRUSH b = w->cls->brush;
		RECT r;
		if (!b) return 0;
		if ((ULONG_PTR)b <= 31) b = GetSysColorBrush((int)(ULONG_PTR)b - 1);
		GetClipBox((HDC)wp, &r);
		FillRect((HDC)wp, &r, b);
		return 1;
	}
	case WM_PAINT: { PAINTSTRUCT p; BeginPaint(h, &p); EndPaint(h, &p); return 0; }
	case WM_PRINT: return print(w, (HDC)wp, lp);
	case WM_SETREDRAW: {
		struct wnd *t = top_of(w);
		if (!wp == !(w->style & WS_VISIBLE)) return 0;
		w->noredraw = !wp;
		if (wp) w->style |= WS_VISIBLE; else w->style &= ~(DWORD)WS_VISIBLE;
		if (t) dcs_refresh(t);
		return 0;
	}
	case WM_CTLCOLORMSGBOX: case WM_CTLCOLOREDIT: case WM_CTLCOLORLISTBOX: case WM_CTLCOLORBTN: case WM_CTLCOLORDLG: case WM_CTLCOLORSCROLLBAR: case WM_CTLCOLORSTATIC: return (LRESULT)control_colour((HDC)wp, m);
	case WM_DRAWITEM: { const DRAWITEMSTRUCT *d = (DRAWITEMSTRUCT *)lp; if (d && d->CtlType == ODT_LISTBOX && d->itemAction & ODA_FOCUS) DrawFocusRect(d->hDC, &d->rcItem); return 0; }

	case WM_SETTEXT: {
		BOOL r = wnd_text_set(w, (const WCHAR *)lp);
		if (wnd_visible(w) && (w->style & WS_CAPTION) == WS_CAPTION && !has_frame(w)) redraw_frame(w);
		return r;
	}
	case WM_GETTEXTLENGTH: return w->text ? (LRESULT)wcslen(w->text) : 0;
	case WM_GETTEXT:
		if (!wp || !lp) return 0;
		user_lock();
		wcs_copy((WCHAR *)lp, w->text ? w->text : L"", wp);
		user_unlock();
		return (LRESULT)wcslen((WCHAR *)lp);
	case WM_GETICON: return (LRESULT)(wp == ICON_BIG ? w->icon : w->iconsm);
	case WM_SETICON: {
		HICON *p = wp == ICON_BIG ? &w->icon : &w->iconsm, o = *p;
		*p = (HICON)lp;
		if (is_top(w)) native_icon(w);
		if (!has_frame(w) && (w->style & WS_CAPTION) == WS_CAPTION) redraw_frame(w);
		return (LRESULT)o;
	}
	case WM_QUERYDRAGICON: return (LRESULT)(w->cls->icon ? w->cls->icon : LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION));
	case WM_ISACTIVEICON: return w->activecap;

	case WM_SYSKEYDOWN:
		if (HIWORD(lp) & KF_ALTDOWN && wp == VK_F4) {
			struct wnd *t = root_of(w);
			if (t->style & WS_DISABLED) t = popup_of(t);
			if (!(t->cls->style & CS_NOCLOSE)) PostMessageW(t->h, WM_SYSCOMMAND, SC_CLOSE, 0);
		} else if (wp == VK_F10) { if (GetKeyState(VK_SHIFT) < 0) { w->q->in->altalone = FALSE; send(w, WM_CONTEXTMENU, (WPARAM)h, -1); } else w->q->in->altalone = TRUE; }
		return 0;
	case WM_KEYUP: case WM_SYSKEYUP:
		if (wp == VK_APPS) { send(w, WM_CONTEXTMENU, (WPARAM)h, -1); return 0; }
		if ((wp == VK_MENU || wp == VK_F10) && w->q->in->altalone) { w->q->in->altalone = FALSE; struct wnd *t = root_of(w); send(t, WM_SYSCOMMAND, SC_KEYMENU, 0); }
		return 0;
	case WM_SYSCHAR:
		w->q->in->altalone = FALSE;
		if (wp == VK_RETURN && w->style & WS_MINIMIZE) { PostMessageW(h, WM_SYSCOMMAND, SC_RESTORE, 0); return 0; }
		if (HIWORD(lp) & KF_ALTDOWN && wp && wp != VK_TAB && wp != VK_ESCAPE && wp != VK_RETURN) {
			if (wp == ' ' && w->style & WS_CHILD) send(w->parent, m, wp, lp);
			else send(root_of(w), WM_SYSCOMMAND, SC_KEYMENU, wp);
		}
		return 0;

	case WM_NOTIFYFORMAT: return w->ansi ? NFR_ANSI : NFR_UNICODE;
	case WM_VKEYTOITEM: case WM_CHARTOITEM: return -1;
	case WM_INPUTLANGCHANGEREQUEST: ActivateKeyboardLayout((HKL)lp, KLF_SETFORPROCESS); return 0;
	case WM_INPUTLANGCHANGE: {
		HWND list[256];
		int n = 0;
		user_lock();
		for (const struct wnd *c = w->child; c && n < COUNT(list); c = c->next) list[n++] = c->h;
		user_unlock();
		for (int i = 0; i < n; i++) if (wnd_peek(list[i])) SendMessageW(list[i], m, wp, lp);
		return 0;
	}
	case WM_UPDATEUISTATE: case WM_CHANGEUISTATE: case WM_QUERYUISTATE: return 0;          /* the marks for the keyboard are always there */
	case WM_IME_CHAR: queue_post(w->q, h, WM_CHAR, wp, lp); return 0;
	case WM_IME_KEYDOWN: queue_post(w->q, h, WM_KEYDOWN, wp, lp); return 0;
	case WM_IME_KEYUP: queue_post(w->q, h, WM_KEYUP, wp, lp); return 0;
	}
	return 0;
}

EXPORT LRESULT WINAPI DefWindowProcW(HWND h, UINT m, WPARAM w, LPARAM l)
{
	struct wnd *t = wnd_peek(h);
	return t ? def_proc(t, m, w, l) : 0;
}
EXPORT LRESULT WINAPI DefWindowProcA(HWND h, UINT m, WPARAM w, LPARAM l)
{
	struct wnd *t = wnd_peek(h);
	if (!t) return 0;
	switch (m) {
	case WM_NCCREATE: case WM_SETTEXT: case WM_GETTEXT: case WM_GETTEXTLENGTH: case WM_IME_CHAR: return send_proc(DefWindowProcW, FALSE, h, m, w, l, TRUE);
	}
	return def_proc(t, m, w, l);
}
