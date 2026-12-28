/* SPDX-License-Identifier: EUPL-1.2 */
/* dialog.c: dialogs from templates, moving between their controls by keyboard, and the message box */
#include "user.h"
#include "names.h"

/* what a dialog keeps beside its three public numbers (DWLP_*) */
struct dlg {
	HFONT font;
	BOOL ownfont;
	int bx, by;                             /* size of a letter: dialog units are a quarter and an eighth of it */
	HWND focus;                             /* control that had the keyboard when another window became active */
	WORD defid;
	BOOL modal, ended;
	INT_PTR result;
	HWND owner;
	BOOL idle;
};

static struct dlg *dlg_of(struct wnd *w)
{
	if (!w) return NULL;
	if (!w->isdialog) {
		/* a window of another class that uses DefDlgProc */
		struct dlg *d = mem_get(sizeof *d);
		if (!d) return NULL;
		d->defid = IDOK;
		d->bx = 8; d->by = 16;
		w->ctl = d;
		w->isdialog = 1;
	}
	return w->ctl;
}

static void base_units(HFONT f, int *bx, int *by)
{
	static const WCHAR abc[] = L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
	HDC dc = CreateCompatibleDC(NULL);
	HGDIOBJ o = SelectObject(dc, f);
	SIZE s = { 0, 0 };
	TEXTMETRICW t = { 0 };
	GetTextExtentPoint32W(dc, abc, 52, &s);
	GetTextMetricsW(dc, &t);
	*bx = max((s.cx / 26 + 1) / 2, 1);
	*by = max((int)t.tmHeight, 1);
	SelectObject(dc, o);
	DeleteDC(dc);
}
EXPORT LONG WINAPI GetDialogBaseUnits(void)
{
	static LONG v;
	if (!v) { int x, y; base_units(GetStockObject(SYSTEM_FONT), &x, &y); v = MAKELONG(x, y); }
	return v;
}
EXPORT WINBOOL WINAPI MapDialogRect(HWND h, LPRECT r)
{
	struct wnd *w = wnd_get(h);
	if (!w || !r) return FALSE;
	const struct dlg *d = dlg_of(w);
	*r = (RECT){ MulDiv(r->left, d->bx, 4), MulDiv(r->top, d->by, 8), MulDiv(r->right, d->bx, 4), MulDiv(r->bottom, d->by, 8) };
	return TRUE;
}

/* ---- controls by number ------------------------------------------------------------------------------------------------ */

EXPORT HWND WINAPI GetDlgItem(HWND h, int id)
{
	struct wnd *w = wnd_get(h);
	HWND r = NULL;
	if (!w) return NULL;
	user_lock();
	for (const struct wnd *c = w->child; c && !r; c = c->next) if ((int)c->id == id) r = c->h;
	user_unlock();
	if (!r) SetLastError(ERROR_CONTROL_ID_NOT_FOUND);
	return r;
}
EXPORT int WINAPI GetDlgCtrlID(HWND h) { struct wnd *w = wnd_get(h); return w && w->style & WS_CHILD ? (int)w->id : 0; }
EXPORT LRESULT WINAPI SendDlgItemMessageW(HWND h, int id, UINT m, WPARAM w, LPARAM l) { HWND c = GetDlgItem(h, id); return c ? SendMessageW(c, m, w, l) : 0; }
EXPORT LRESULT WINAPI SendDlgItemMessageA(HWND h, int id, UINT m, WPARAM w, LPARAM l) { HWND c = GetDlgItem(h, id); return c ? SendMessageA(c, m, w, l) : 0; }
EXPORT WINBOOL WINAPI SetDlgItemTextW(HWND h, int id, LPCWSTR s) { HWND c = GetDlgItem(h, id); return c && SetWindowTextW(c, s); }
EXPORT WINBOOL WINAPI SetDlgItemTextA(HWND h, int id, LPCSTR s) { HWND c = GetDlgItem(h, id); return c && SetWindowTextA(c, s); }
EXPORT UINT WINAPI GetDlgItemTextW(HWND h, int id, LPWSTR b, int n) { HWND c = GetDlgItem(h, id); if (b && n > 0) *b = 0; return c ? (UINT)GetWindowTextW(c, b, n) : 0; }
EXPORT UINT WINAPI GetDlgItemTextA(HWND h, int id, LPSTR b, int n) { HWND c = GetDlgItem(h, id); if (b && n > 0) *b = 0; return c ? (UINT)GetWindowTextA(c, b, n) : 0; }
EXPORT WINBOOL WINAPI SetDlgItemInt(HWND h, int id, UINT v, WINBOOL sign) { WCHAR b[16]; wsprintfW(b, sign ? L"%d" : L"%u", v); return SetDlgItemTextW(h, id, b); }
EXPORT UINT WINAPI GetDlgItemInt(HWND h, int id, WINBOOL *ok, WINBOOL sign)
{
	WCHAR b[24], *p = b;
	BOOL neg = FALSE, any = FALSE, bad = FALSE;
	ULONGLONG v = 0;
	if (ok) *ok = FALSE;
	if (!GetDlgItemTextW(h, id, b, COUNT(b))) return 0;
	while (*p == ' ' || *p == '\t') p++;
	if (sign && (*p == '-' || *p == '+')) neg = *p++ == '-';
	for (; *p >= '0' && *p <= '9'; p++) { v = v * 10 + (ULONGLONG)(*p - '0'); any = TRUE; if (v > 0xffffffffu) bad = TRUE; }
	while (*p == ' ' || *p == '\t') p++;
	if (!any || *p || bad || (sign && v > 0x7fffffffu + (neg ? 1u : 0u))) return 0;
	if (ok) *ok = TRUE;
	return neg ? 0u - (UINT)v : (UINT)v;
}
EXPORT WINBOOL WINAPI CheckDlgButton(HWND h, int id, UINT v) { HWND c = GetDlgItem(h, id); if (!c) return FALSE; SendMessageW(c, BM_SETCHECK, v, 0); return TRUE; }
EXPORT UINT WINAPI IsDlgButtonChecked(HWND h, int id) { return (UINT)SendDlgItemMessageW(h, id, BM_GETCHECK, 0, 0); }
EXPORT WINBOOL WINAPI CheckRadioButton(HWND h, int first, int last, int which)
{
	struct wnd *w = wnd_get(h);
	HWND list[256];
	int n = 0;
	if (!w) return FALSE;
	user_lock();
	for (const struct wnd *c = w->child; c && n < COUNT(list); c = c->next) if ((int)c->id >= first && (int)c->id <= last) list[n++] = c->h;
	user_unlock();
	for (int i = 0; i < n; i++) if (wnd_peek(list[i])) SendMessageW(list[i], BM_SETCHECK, GetDlgCtrlID(list[i]) == which, 0);
	return TRUE;
}

/* ---- from one control to the next ---------------------------------------------------------------------------------------------- */

struct order { HWND h[1024]; int n; };
/* all controls in their order; those that only hold others are looked into. Lock held */
static void order_of(struct order *o, const struct wnd *w)
{
	for (const struct wnd *c = w->child; c && o->n < COUNT(o->h); c = c->next) {
		if (c->ex & WS_EX_CONTROLPARENT && c->child) { if ((c->style & (WS_VISIBLE | WS_DISABLED)) == WS_VISIBLE) order_of(o, c); }
		else o->h[o->n++] = c->h;
	}
}
static struct order *controls(HWND h)
{
	struct wnd *w = wnd_get(h);
	struct order *o = w ? mem_get(sizeof *o) : NULL;
	if (!o) return NULL;
	user_lock();
	order_of(o, w);
	user_unlock();
	return o;
}
/* place of a control, or of the control it is a part of (the text field of a combo box) */
static int place_of(const struct order *o, HWND h, HWND dlg)
{
	for (struct wnd *w = wnd_peek(h); w && w->h != dlg && w->style & WS_CHILD; w = w->parent) for (int i = 0; i < o->n; i++) if (o->h[i] == w->h) return i;
	return -1;
}
static BOOL usable(HWND h, DWORD need) { const struct wnd *w = wnd_peek(h); return w && (w->style & (WS_VISIBLE | WS_DISABLED | need)) == (WS_VISIBLE | need); }

EXPORT HWND WINAPI GetNextDlgTabItem(HWND h, HWND c, WINBOOL prev)
{
	AUTOFREE struct order *o = controls(h);
	if (!o || !o->n) return NULL;
	int at = c ? place_of(o, c, h) : -1;
	if (at < 0) at = prev ? o->n : -1;
	for (int i = 0, k = at; i < o->n; i++) {
		k = prev ? (k <= 0 ? o->n - 1 : k - 1) : (k >= o->n - 1 ? 0 : k + 1);
		if (usable(o->h[k], WS_TABSTOP)) return o->h[k];
	}
	return c;
}
EXPORT HWND WINAPI GetNextDlgGroupItem(HWND h, HWND c, WINBOOL prev)
{
	AUTOFREE struct order *o = controls(h);
	if (!o || !o->n) return NULL;
	int at = c ? place_of(o, c, h) : 0, first, last;
	if (at < 0) return NULL;
	/* a group lasts from a control with WS_GROUP to the one before the next */
	for (first = at; first > 0 && !(GetWindowLongW(o->h[first], GWL_STYLE) & WS_GROUP); first--) ;
	for (last = at + 1; last < o->n && !(GetWindowLongW(o->h[last], GWL_STYLE) & WS_GROUP); last++) ;
	for (int i = first, k = at; i < last; i++) {
		k = prev ? (k <= first ? last - 1 : k - 1) : (k >= last - 1 ? first : k + 1);
		if (usable(o->h[k], 0) && !(SendMessageW(o->h[k], WM_GETDLGCODE, 0, 0) & DLGC_STATIC)) return o->h[k];
	}
	return c;
}

static UINT code_of(HWND c) { return c ? (UINT)SendMessageW(c, WM_GETDLGCODE, 0, 0) : 0; }
static void set_default(HWND b, BOOL on)
{
	UINT c = code_of(b);
	if (on ? c & DLGC_UNDEFPUSHBUTTON : c & DLGC_DEFPUSHBUTTON) SendMessageW(b, BM_SETSTYLE, on ? BS_DEFPUSHBUTTON : BS_PUSHBUTTON, TRUE);
}
/* the button that Enter presses is marked: the one with the focus, else the one the dialog named */
static void mark_default(HWND h, struct dlg *d, HWND now_)
{
	AUTOFREE struct order *o = controls(h);
	UINT c = code_of(now_);
	HWND keep = c & (DLGC_DEFPUSHBUTTON | DLGC_UNDEFPUSHBUTTON) ? now_ : GetDlgItem(h, d->defid);
	for (int i = 0; o && i < o->n; i++) if (o->h[i] != keep) set_default(o->h[i], FALSE);
	if (keep) set_default(keep, TRUE);
}
static void dlg_focus(HWND h, HWND c)
{
	struct wnd *w = wnd_peek(h);
	if (!w || !wnd_peek(c)) return;
	if (code_of(c) & DLGC_HASSETSEL) SendMessageW(c, EM_SETSEL, 0, -1);
	SetFocus(c);
	if ((w = wnd_peek(h))) mark_default(h, dlg_of(w), c);
}

static void save_focus(struct wnd *w, struct dlg *d)
{
	struct wnd *f = w->q->in->focus;
	if (f && f != w && is_child(w, f)) d->focus = f->h;
}
static BOOL restore_focus(struct wnd *w, struct dlg *d)
{
	HWND c = wnd_peek(d->focus) ? d->focus : NULL;
	if (w->style & WS_MINIMIZE) return FALSE;
	if (!c || !usable(c, 0)) c = GetNextDlgTabItem(w->h, NULL, FALSE);
	if (!c) return FALSE;
	d->focus = NULL;
	if (!usable(c, 0)) return FALSE;
	dlg_focus(w->h, c);
	return TRUE;
}

/* ---- the procedure of a dialog -------------------------------------------------------------------------------------------------------- */

static LRESULT def_dlg(struct wnd *w, UINT m, WPARAM wp, LPARAM lp, BOOL ansi)
{
	HWND h = w->h;
	struct dlg *d = dlg_of(w);
	LONG_PTR *num = (LONG_PTR *)w->extra;
	if (!d || !num || w->cbextra < DLGWINDOWEXTRA) return ansi ? DefWindowProcA(h, m, wp, lp) : DefWindowProcW(h, m, wp, lp);
	DLGPROC fn = (DLGPROC)num[1];
	num[0] = 0;
	if (fn) {
		INT_PTR r = fn(h, m, wp, lp);
		if (wnd_peek(h) != w) return r;
		if (r) {
			switch (m) {
			case WM_CTLCOLORMSGBOX: case WM_CTLCOLOREDIT: case WM_CTLCOLORLISTBOX: case WM_CTLCOLORBTN: case WM_CTLCOLORDLG: case WM_CTLCOLORSCROLLBAR: case WM_CTLCOLORSTATIC:
			case WM_COMPAREITEM: case WM_VKEYTOITEM: case WM_CHARTOITEM: case WM_QUERYDRAGICON: case WM_INITDIALOG: return r;
			}
			return num[0];
		}
	}
	switch (m) {
	case WM_ERASEBKGND: {
		RECT r;
		HBRUSH b = (HBRUSH)SendMessageW(h, WM_CTLCOLORDLG, wp, (LPARAM)h);
		if (!b) b = (HBRUSH)DefWindowProcW(h, WM_CTLCOLORDLG, wp, (LPARAM)h);
		GetClipBox((HDC)wp, &r);
		FillRect((HDC)wp, &r, b);
		return 1;
	}
	case WM_NCDESTROY: {
		LRESULT r = DefWindowProcW(h, m, wp, lp);
		w->ctl = NULL;
		w->isdialog = 0;
		if (d->ownfont) DeleteObject(d->font);
		mem_put(d);
		return r;
	}
	case WM_SHOWWINDOW: if (!wp) save_focus(w, d); break;
	case WM_ACTIVATE:
		if (LOWORD(wp) == WA_INACTIVE) { save_focus(w, d); return 0; }
		if (restore_focus(w, d)) return 0;
		if (!(w->style & WS_MINIMIZE)) SetFocus(h);
		return 0;
	case WM_SETFOCUS: if (restore_focus(w, d)) return 0; break;
	case WM_GETFONT: return (LRESULT)d->font;
	case WM_SETFONT: return 0;
	case DM_GETDEFID: return d->defid ? MAKELRESULT(d->defid, DC_HASDEFID) : 0;
	case DM_SETDEFID: {
		HWND c = w->q->in->focus ? w->q->in->focus->h : NULL;
		set_default(GetDlgItem(h, d->defid), FALSE);
		d->defid = LOWORD(wp);
		if (!(code_of(c) & (DLGC_DEFPUSHBUTTON | DLGC_UNDEFPUSHBUTTON)) || GetParent(c) != h) set_default(GetDlgItem(h, d->defid), TRUE);
		return TRUE;
	}
	case DM_REPOSITION: {
		RECT r = wnd_screen(w), s;
		MONITORINFO mi = { .cbSize = sizeof mi };
		GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi);
		s = mi.rcWork;
		int x = max(s.left, min(r.left, s.right - rc_w(&r))), y = max(s.top, min(r.top, s.bottom - rc_h(&r)));
		if (x != r.left || y != r.top) SetWindowPos(h, NULL, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
		return 0;
	}
	case WM_NEXTDLGCTL: {
		HWND c = LOWORD(lp) ? (HWND)wp : GetNextDlgTabItem(h, HND(w->q->in->focus), wp != 0);
		if (c) dlg_focus(h, c);
		return 0;
	}
	case WM_ENTERMENULOOP: case WM_LBUTTONDOWN: case WM_NCLBUTTONDOWN: {
		/* an open list of a combo box closes */
		HWND f = HND(w->q->in->focus);
		struct wnd *p = f ? wnd_peek(f) : NULL;
		while (p && p->style & WS_CHILD && p->parent != w && p->parent) p = p->parent;
		if (p && p->cls->name && !_wcsicmp(p->cls->name, L"ComboBox")) SendMessageW(p->h, CB_SHOWDROPDOWN, FALSE, 0);
		break;
	}
	case WM_CLOSE: {
		HWND c = GetDlgItem(h, IDCANCEL);
		if (c && !IsWindowEnabled(c)) MessageBeep(0); else PostMessageW(h, WM_COMMAND, MAKEWPARAM(IDCANCEL, BN_CLICKED), (LPARAM)c);
		return 0;
	}
	}
	return ansi ? DefWindowProcA(h, m, wp, lp) : DefWindowProcW(h, m, wp, lp);
}
EXPORT LRESULT WINAPI DefDlgProcW(HWND h, UINT m, WPARAM w, LPARAM l) { struct wnd *t = wnd_peek(h); return t ? def_dlg(t, m, w, l, FALSE) : 0; }
EXPORT LRESULT WINAPI DefDlgProcA(HWND h, UINT m, WPARAM w, LPARAM l) { struct wnd *t = wnd_peek(h); return t ? def_dlg(t, m, w, l, TRUE) : 0; }

/* ---- keys in a dialog -------------------------------------------------------------------------------------------------------------------- */

static WCHAR up(WCHAR c) { return (WCHAR)(ULONG_PTR)CharUpperW((LPWSTR)(ULONG_PTR)c); }
static WCHAR letter_of(const WCHAR *s)
{
	for (; *s; s++) if (*s == '&') { if (s[1] == '&') s++; else return up(s[1]); }
	return 0;
}

/* Alt and a letter: the control whose text has it underlined, or the next one that can have the keyboard after such a text */
static BOOL letter(HWND h, WCHAR c, HWND from)
{
	AUTOFREE struct order *o = controls(h);
	c = up(c);
	if (!o || !o->n || !c) return FALSE;
	int at = place_of(o, from, h);
	for (int i = 0; i < o->n; i++) {
		int k = (at + 1 + i + o->n) % o->n;
		HWND x = o->h[k];
		WCHAR s[256];
		if (!usable(x, 0)) continue;
		UINT code = code_of(x);
		if (code & DLGC_WANTCHARS && !(code & (DLGC_BUTTON | DLGC_STATIC))) continue;           /* its text is what the user wrote */
		const struct wnd *xw = wnd_peek(x);
		if (code & DLGC_STATIC && xw && (xw->style & SS_NOPREFIX) && !(code & DLGC_BUTTON)) continue;
		if (!GetWindowTextW(x, s, COUNT(s)) || letter_of(s) != c) continue;
		if (code & DLGC_BUTTON && !(code & DLGC_STATIC)) {
			dlg_focus(h, x);
			if (code & DLGC_RADIOBUTTON) SendMessageW(x, BM_CLICK, 0, 0);
			else if (code & (DLGC_DEFPUSHBUTTON | DLGC_UNDEFPUSHBUTTON)) SendMessageW(GetParent(x), WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(x), BN_CLICKED), (LPARAM)x);
			else SendMessageW(x, BM_CLICK, 0, 0);
			return TRUE;
		}
		for (int j = 0; j < o->n; j++) {
			HWND y = o->h[(k + j) % o->n];
			if (usable(y, 0) && !(code_of(y) & DLGC_STATIC)) { dlg_focus(h, y); return TRUE; }
		}
	}
	return FALSE;
}

EXPORT WINBOOL WINAPI IsDialogMessageW(HWND h, LPMSG m)
{
	struct wnd *w = wnd_peek(h);
	if (!w || !m || !m->hwnd || (m->hwnd != h && !IsChild(h, m->hwnd))) return FALSE;
	if (hook_any(WH_MSGFILTER) && hook_call(WH_MSGFILTER, MSGF_DIALOGBOX, 0, (LPARAM)m, FALSE)) return TRUE;
	switch (m->message) {
	case WM_KEYDOWN: {
		UINT want = (UINT)SendMessageW(m->hwnd, WM_GETDLGCODE, m->wParam, (LPARAM)m);
		if (want & DLGC_WANTMESSAGE) break;
		HWND f = HND(w->q->in->focus);
		BOOL shift = GetKeyState(VK_SHIFT) < 0;
		switch (m->wParam) {
		case VK_TAB: if (want & DLGC_WANTTAB) break; SendMessageW(h, WM_NEXTDLGCTL, shift, 0); return TRUE;
		case VK_LEFT: case VK_UP: case VK_RIGHT: case VK_DOWN: {
			if (want & DLGC_WANTARROWS) break;
			HWND n = GetNextDlgGroupItem(h, f, m->wParam == VK_LEFT || m->wParam == VK_UP);
			if (!n || n == f) return TRUE;
			UINT c = code_of(n);
			dlg_focus(h, n);
			if (c & DLGC_RADIOBUTTON && (GetWindowLongW(n, GWL_STYLE) & BS_TYPEMASK) == BS_AUTORADIOBUTTON) SendMessageW(n, BM_CLICK, 0, 0);
			return TRUE;
		}
		case VK_ESCAPE: case VK_CANCEL: {
			HWND c = GetDlgItem(h, IDCANCEL);
			if (c && !IsWindowEnabled(c)) return TRUE;
			SendMessageW(h, WM_COMMAND, MAKEWPARAM(IDCANCEL, BN_CLICKED), (LPARAM)c);
			return TRUE;
		}
		case VK_RETURN: case VK_EXECUTE: {
			UINT c = code_of(f);
			int id = IDOK;
			HWND b = NULL, p = h;
			if (c & DLGC_DEFPUSHBUTTON && f) { b = f; id = GetDlgCtrlID(f); p = GetParent(f); }
			else { DWORD r = (DWORD)SendMessageW(h, DM_GETDEFID, 0, 0); if (HIWORD(r) == DC_HASDEFID) id = LOWORD(r); b = GetDlgItem(h, id); }
			if (b && !IsWindowEnabled(b)) { MessageBeep(0); return TRUE; }
			SendMessageW(p, WM_COMMAND, MAKEWPARAM(id, BN_CLICKED), (LPARAM)b);
			return TRUE;
		}
		}
		break;
	}
	case WM_CHAR: {
		UINT want = (UINT)SendMessageW(m->hwnd, WM_GETDLGCODE, m->wParam, (LPARAM)m);
		if (want & (DLGC_WANTCHARS | DLGC_WANTMESSAGE)) break;
		if (m->wParam == VK_TAB || m->wParam == ' ' || m->wParam == VK_RETURN || m->wParam == VK_ESCAPE) break;
		if (!letter(h, (WCHAR)m->wParam, m->hwnd)) MessageBeep(0);
		return TRUE;
	}
	case WM_SYSCHAR: if (m->wParam != ' ' && letter(h, (WCHAR)m->wParam, m->hwnd)) return TRUE; break;
	}
	TranslateMessage(m);
	DispatchMessageW(m);
	return TRUE;
}
EXPORT WINBOOL WINAPI IsDialogMessageA(HWND h, LPMSG m)
{
	if (m && (m->message == WM_CHAR || m->message == WM_SYSCHAR) && m->wParam > 0x7f) {
		MSG t = *m;
		char c = (char)m->wParam;
		WCHAR u = 0;
		MultiByteToWideChar(CP_ACP, 0, &c, 1, &u, 1);
		t.wParam = u;
		return IsDialogMessageW(h, &t);
	}
	return IsDialogMessageW(h, m);
}

/* ---- templates ------------------------------------------------------------------------------------------------------------------------------- */

struct head { BOOL ex; DWORD help, style, exstyle; int n, x, y, cx, cy; const WCHAR *menu, *cls, *title, *face; int points, weight; BYTE italic, charset; };

/* 0 nothing, 0xffff a number, else a text. The answer is what CreateWindow takes */
static const WORD *name_at(const WORD *p, const WCHAR **o)
{
	if (*p == 0xffff) { *o = MAKEINTRESOURCEW(p[1]); return p + 2; }
	*o = *p ? (const WCHAR *)p : NULL;
	while (*p) p++;
	return p + 1;
}
static const WORD *head_read(const void *t, struct head *o)
{
	const WORD *p = t;
	const DWORD *d = t;
	memset(o, 0, sizeof *o);
	o->ex = p[0] == 1 && p[1] == 0xffff;
	if (o->ex) { o->help = d[1]; o->exstyle = d[2]; o->style = d[3]; p += 8; } else { o->style = d[0]; o->exstyle = d[1]; p += 4; }
	o->n = p[0];
	o->x = (SHORT)p[1]; o->y = (SHORT)p[2]; o->cx = (SHORT)p[3]; o->cy = (SHORT)p[4];
	p = name_at(p + 5, &o->menu);
	p = name_at(p, &o->cls);
	o->title = (const WCHAR *)p;
	while (*p) p++;
	p++;
	if (o->style & DS_SETFONT) {
		o->points = (SHORT)*p++;
		o->weight = FW_NORMAL;
		o->charset = DEFAULT_CHARSET;
		if (o->points == 0x7fff) return p;              /* the font of message boxes */
		if (o->ex) { o->weight = *p++; o->italic = LOBYTE(*p); o->charset = HIBYTE(*p); p++; }
		o->face = (const WCHAR *)p;
		while (*p) p++;
		p++;
	}
	return p;
}
static const WORD *aligned(const WORD *p, const void *base) { return (const WORD *)((const BYTE *)base + (((const BYTE *)p - (const BYTE *)base + 3) & ~3)); }

static BOOL make_items(HWND h, struct dlg *d, HINSTANCE inst, const void *base, const WORD *p, const struct head *t, BOOL ansi)
{
	static const WCHAR *const known[6] = { L"Button", L"Edit", L"Static", L"ListBox", L"ScrollBar", L"ComboBox" };
	for (int i = 0; i < t->n; i++) {
		DWORD style, ex, help = 0, id;
		int x, y, cx, cy;
		const WCHAR *cls, *title;
		p = aligned(p, base);
		const DWORD *q = (const DWORD *)p;
		if (t->ex) { help = q[0]; ex = q[1]; style = q[2]; p += 6; } else { style = q[0]; ex = q[1]; p += 4; }
		x = (SHORT)p[0]; y = (SHORT)p[1]; cx = (SHORT)p[2]; cy = (SHORT)p[3];
		if (t->ex) { id = *(const DWORD *)(p + 4); p += 6; } else { id = p[4]; p += 5; }
		p = name_at(p, &cls);
		if (IS_INTRESOURCE(cls)) { UINT k = LOWORD(cls) - 0x80; cls = k < 6 ? known[k] : MAKEINTRESOURCEW(LOWORD(cls)); }
		WCHAR num[3] = { 0xffff, 0, 0 };
		if (*p == 0xffff) { num[1] = p[1]; title = num; p += 2; } else { title = (const WCHAR *)p; while (*p) p++; p++; }
		WORD extra = *p;
		const void *param = extra ? p : NULL;
		p = (const WORD *)((const BYTE *)(p + 1) + extra);
		if (extra && !t->ex && extra >= 2) p = (const WORD *)((const BYTE *)p - 2);           /* there the count includes itself */
		style |= WS_CHILD;
		/* a plain border is shown sunken, as in every dialog since Windows 95 */
		if (style & WS_BORDER && !IS_INTRESOURCE(cls) && (!_wcsicmp(cls, L"Edit") || !_wcsicmp(cls, L"ListBox") || !_wcsicmp(cls, L"ComboBox"))) { style &= ~(DWORD)WS_BORDER; ex |= WS_EX_CLIENTEDGE; }
		int px = MulDiv(x, d->bx, 4), py = MulDiv(y, d->by, 8);
		HWND c = CreateWindowExW(ex | WS_EX_NOPARENTNOTIFY, cls, title, style, px, py, MulDiv(cx, d->bx, 4), MulDiv(cy, d->by, 8), h, (HMENU)(LONG_PTR)(int)id, inst, (void *)param);
		if (!wnd_peek(h)) return FALSE;
		if (!c) { if (t->style & DS_NOFAILCREATE) continue; return FALSE; }
		if (help) SetWindowContextHelpId(c, help);
		if (d->font) SendMessageW(c, WM_SETFONT, (WPARAM)d->font, FALSE);
		if (code_of(c) & DLGC_DEFPUSHBUTTON) d->defid = LOWORD(id);
	}
	UNUSED(ansi);
	return TRUE;
}

static HWND make(HINSTANCE inst, const void *tmpl, HWND owner, DLGPROC fn, LPARAM param, BOOL modal, BOOL ansi, INT_PTR *result)
{
	struct head t;
	struct queue *q = queue_get();
	if (!tmpl || !q) return NULL;
	const WORD *items = head_read(tmpl, &t);
	struct wnd *own = owner ? wnd_get(owner) : NULL;
	if (owner && !own) return NULL;
	struct dlg *d = mem_get(sizeof *d);
	if (!d) return NULL;
	d->defid = 0;
	/* the font first: everything is measured with it */
	if (t.style & DS_SETFONT) {
		LOGFONTW f = ncm()->lfMessageFont;
		if (t.points != 0x7fff) {
			f.lfHeight = -MulDiv(t.points, dpi_now(), 72);
			f.lfWeight = t.weight;
			f.lfItalic = t.italic;
			f.lfCharSet = t.charset;
			wcs_copy(f.lfFaceName, t.face ? t.face : L"", LF_FACESIZE);
			if (!_wcsicmp(f.lfFaceName, L"MS Shell Dlg")) wcscpy(f.lfFaceName, L"Microsoft Sans Serif"); else if (!_wcsicmp(f.lfFaceName, L"MS Shell Dlg 2")) wcscpy(f.lfFaceName, L"Tahoma");
		}
		d->font = CreateFontIndirectW(&f);
		d->ownfont = d->font != NULL;
	}
	if (d->font) base_units(d->font, &d->bx, &d->by); else { LONG u = GetDialogBaseUnits(); d->bx = LOWORD(u); d->by = HIWORD(u); }

	DWORD style = t.style & ~(DWORD)WS_VISIBLE, ex = t.exstyle;
	if (style & DS_MODALFRAME) ex |= WS_EX_DLGMODALFRAME;
	if (style & DS_CONTEXTHELP) ex |= WS_EX_CONTEXTHELP;
	if (style & DS_CONTROL) { ex |= WS_EX_CONTROLPARENT; style &= ~(DWORD)(WS_CAPTION | WS_SYSMENU); }
	if (style & DS_SYSMODAL) ex |= WS_EX_TOPMOST;
	BOOL child = (style & WS_CHILD) != 0;
	HMENU menu = t.menu ? LoadMenuW(inst, t.menu) : NULL;
	RECT r = { 0, 0, MulDiv(t.cx, d->bx, 4), MulDiv(t.cy, d->by, 8) };
	AdjustWindowRectEx(&r, style, menu != NULL, ex);
	int cx = rc_w(&r), cy = rc_h(&r), x = CW_USEDEFAULT, y = CW_USEDEFAULT;
	MONITORINFO mi = { .cbSize = sizeof mi };
	GetMonitorInfoW(own && !child ? MonitorFromWindow(owner, MONITOR_DEFAULTTOPRIMARY) : MonitorFromPoint((POINT){ 0, 0 }, MONITOR_DEFAULTTOPRIMARY), &mi);
	if (child) { x = MulDiv(t.x, d->bx, 4); y = MulDiv(t.y, d->by, 8); if (style & DS_CONTROL) { x += r.left; y += r.top; } }
	else {
		if (style & DS_CENTER) { x = (mi.rcWork.left + mi.rcWork.right - cx) / 2; y = (mi.rcWork.top + mi.rcWork.bottom - cy) / 2; }
		else if (style & DS_CENTERMOUSE) { x = pointer_now.x - cx / 2; y = pointer_now.y - cy / 2; }
		else if (t.x == (SHORT)0x8000) { x = mi.rcWork.left + 32; y = mi.rcWork.top + 32; }
		else {
			POINT o = { 0, 0 };
			if (own && !(style & DS_ABSALIGN)) o = own->style & WS_MINIMIZE ? (POINT){ own->normal.left, own->normal.top } : client_origin(own);
			x = o.x + MulDiv(t.x, d->bx, 4) + r.left;
			y = o.y + MulDiv(t.y, d->by, 8) + r.top;
		}
		/* on the screen as a whole */
		x = max(mi.rcWork.left, min(x, mi.rcWork.right - cx));
		y = max(mi.rcWork.top, min(y, mi.rcWork.bottom - cy));
	}
	/* the owner of a modal dialog is a top-level window; it takes no input meanwhile */
	struct wnd *ot = own && !child ? top_of(own) : NULL;
	HWND oh = HND(ot);
	BOOL off = FALSE;
	if (modal && ot && !(ot->style & WS_DISABLED)) { off = TRUE; if (q->in->capture) set_capture(NULL, 0); EnableWindow(oh, FALSE); }
	d->modal = modal;
	d->owner = off ? oh : NULL;
	d->idle = modal && !(style & DS_NOIDLEMSG);

	HWND h = CreateWindowExW(ex, t.cls ? t.cls : MAKEINTRESOURCEW(32770), t.title, style, x, y, cx, cy, child ? owner : oh ? oh : owner, menu, inst, NULL);
	struct wnd *w = wnd_peek(h);
	if (!w) { if (d->ownfont) DeleteObject(d->font); mem_put(d); if (off) EnableWindow(oh, TRUE); return NULL; }
	mem_put(w->ctl);                                        /* messages of its creation made an empty one */
	w->ctl = d;
	w->isdialog = 1;
	if (ansi && !t.cls) { w->proc = DefDlgProcA; w->ansi = TRUE; }
	if (w->cbextra >= DLGWINDOWEXTRA) SetWindowLongPtrW(h, DWLP_DLGPROC, (LONG_PTR)fn);
	if (t.help) w->help = t.help;
	if (d->font) SendMessageW(h, WM_SETFONT, (WPARAM)d->font, 0);
	if (!make_items(h, d, inst, tmpl, items, &t, ansi)) { if (wnd_peek(h)) DestroyWindow(h); if (off) EnableWindow(oh, TRUE); return NULL; }
	if (!wnd_peek(h)) goto gone;

	HWND first = GetNextDlgTabItem(h, NULL, FALSE);
	if (!first) first = GetNextDlgGroupItem(h, NULL, FALSE);
	if (!first && w->child) first = w->child->h;
	d->focus = first;
	BOOL take = fn && SendMessageW(h, WM_INITDIALOG, (WPARAM)first, param) != 0;
	if (!wnd_peek(h)) goto gone;
	if (take && !child) {
		first = GetNextDlgTabItem(h, NULL, FALSE);
		if (first && !(w->style & WS_VISIBLE)) { d->focus = first; if (code_of(first) & DLGC_HASSETSEL) SendMessageW(first, EM_SETSEL, 0, -1); mark_default(h, d, first); }
		else if (first) dlg_focus(h, first);
	} else if (take && first) dlg_focus(h, first);
	else if (!take) { save_focus(w, d); if (!d->focus || !wnd_peek(d->focus)) d->focus = first; }
	if (!wnd_peek(h)) goto gone;
	if (!modal) { if (t.style & WS_VISIBLE && !(w->style & WS_VISIBLE)) { ShowWindow(h, SW_SHOWNORMAL); if (wnd_peek(h)) UpdateWindow(h); } return wnd_peek(h) ? h : NULL; }

	/* the loop of a modal dialog */
	if (!d->ended && !(w->style & WS_VISIBLE)) ShowWindow(h, SW_SHOWNORMAL);
	MSG m;
	while (wnd_peek(h) && !d->ended) {
		if (!peek(&m, NULL, 0, 0, PM_REMOVE)) {
			if (d->idle && oh && wnd_peek(oh)) { SendMessageW(oh, WM_ENTERIDLE, MSGF_DIALOGBOX, (LPARAM)h); if (!wnd_peek(h) || d->ended) break; if (peek(&m, NULL, 0, 0, PM_NOREMOVE)) continue; }
			msg_loop_wait();
			continue;
		}
		if (m.message == WM_QUIT) { PostQuitMessage((int)m.wParam); d = wnd_peek(h) ? d : NULL; if (d) d->result = -1; break; }
		if (!IsDialogMessageW(h, &m)) { TranslateMessage(&m); DispatchMessageW(&m); }
	}
	if (wnd_peek(h)) {
		*result = d->result;
		if (off) EnableWindow(oh, TRUE);
		DestroyWindow(h);
	} else if (off) EnableWindow(oh, TRUE);
	if (off && wnd_peek(oh) && !foreground) { struct wnd *a = wnd_peek(oh); if (a) set_active(a, WA_ACTIVE, TRUE); }
	return h;
gone:
	if (off) EnableWindow(oh, TRUE);
	return NULL;
}

EXPORT WINBOOL WINAPI EndDialog(HWND h, INT_PTR result)
{
	struct wnd *w = wnd_get(h);
	if (!w || !w->isdialog) return FALSE;
	struct dlg *d = w->ctl;
	if (!d) return FALSE;
	d->result = result;
	d->ended = TRUE;
	if (!d->modal) return TRUE;
	/* the owner can be active again before this one goes, so no other program comes to the front */
	if (d->owner && wnd_peek(d->owner)) EnableWindow(d->owner, TRUE);
	if (wnd_peek(h)) SetWindowPos(h, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_HIDEWINDOW);
	if (d->owner && wnd_peek(d->owner) && w->q->in->active == w) { struct wnd *o = popup_of(wnd_peek(d->owner)); set_active(o == w ? wnd_peek(d->owner) : o, WA_ACTIVE, TRUE); }
	PostMessageW(h, WM_NULL, 0, 0);
	return TRUE;
}

EXPORT HWND WINAPI CreateDialogIndirectParamW(HINSTANCE m, LPCDLGTEMPLATEW t, HWND o, DLGPROC f, LPARAM p) { INT_PTR r; return make(m, t, o, f, p, FALSE, FALSE, &r); }
EXPORT HWND WINAPI CreateDialogIndirectParamA(HINSTANCE m, LPCDLGTEMPLATEA t, HWND o, DLGPROC f, LPARAM p) { INT_PTR r; return make(m, t, o, f, p, FALSE, TRUE, &r); }
EXPORT INT_PTR WINAPI DialogBoxIndirectParamW(HINSTANCE m, LPCDLGTEMPLATEW t, HWND o, DLGPROC f, LPARAM p) { INT_PTR r = -1; if (o && !wnd_get(o)) return 0; make(m, t, o, f, p, TRUE, FALSE, &r); return r; }
EXPORT INT_PTR WINAPI DialogBoxIndirectParamA(HINSTANCE m, LPCDLGTEMPLATEA t, HWND o, DLGPROC f, LPARAM p) { INT_PTR r = -1; if (o && !wnd_get(o)) return 0; make(m, t, o, f, p, TRUE, TRUE, &r); return r; }
static const void *find(HINSTANCE m, LPCWSTR n) { HRSRC r = FindResourceW(m, n, (LPCWSTR)RT_DIALOG); return r ? LockResource(LoadResource(m, r)) : NULL; }
EXPORT HWND WINAPI CreateDialogParamW(HINSTANCE m, LPCWSTR n, HWND o, DLGPROC f, LPARAM p) { const void *t = find(m, n); return t ? CreateDialogIndirectParamW(m, t, o, f, p) : NULL; }
EXPORT HWND WINAPI CreateDialogParamA(HINSTANCE m, LPCSTR n, HWND o, DLGPROC f, LPARAM p)
{
	AUTOFREE WCHAR *w = IS_INTRESOURCE(n) ? NULL : wide_of(CP_ACP, n, -1);
	const void *t = find(m, w ? w : (LPCWSTR)n);
	return t ? CreateDialogIndirectParamA(m, t, o, f, p) : NULL;
}
EXPORT INT_PTR WINAPI DialogBoxParamW(HINSTANCE m, LPCWSTR n, HWND o, DLGPROC f, LPARAM p) { const void *t = find(m, n); return t ? DialogBoxIndirectParamW(m, t, o, f, p) : -1; }
EXPORT INT_PTR WINAPI DialogBoxParamA(HINSTANCE m, LPCSTR n, HWND o, DLGPROC f, LPARAM p)
{
	AUTOFREE WCHAR *w = IS_INTRESOURCE(n) ? NULL : wide_of(CP_ACP, n, -1);
	const void *t = find(m, w ? w : (LPCWSTR)n);
	return t ? DialogBoxIndirectParamA(m, t, o, f, p) : -1;
}
void dialogs_register(void) { class_system(MAKEINTRESOURCEW(32770), CS_SAVEBITS | CS_DBLCLKS, DefDlgProcW, DLGWINDOWEXTRA, (HCURSOR)(ULONG_PTR)32512, NULL); }

/* ---- the message box ----------------------------------------------------------------------------------------------------------------------------- */

struct mbox { const MSGBOXPARAMSW *p; DWORD ms; int cx, cy, band; const BYTE *ids; int n, def; HFONT font; HICON icon; RECT text, ic; int bw, bh; };

static const struct { WORD id; const WCHAR *s; } label[] = { { IDOK, L"OK" }, { IDCANCEL, L"Cancel" }, { IDABORT, L"&Abort" }, { IDRETRY, L"&Retry" }, { IDIGNORE, L"&Ignore" }, { IDYES, L"&Yes" }, { IDNO, L"&No" }, { IDCLOSE, L"&Close" }, { IDHELP, L"Help" }, { IDTRYAGAIN, L"&Try Again" }, { IDCONTINUE, L"&Continue" } };
static const WCHAR *label_of(int id) { for (int i = 0; i < COUNT(label); i++) if (label[i].id == id) return label[i].s; return L""; }
EXPORT LPCWSTR WINAPI MB_GetString(UINT i) { return i < COUNT(label) ? label[i].s : NULL; }

static const WCHAR *res_text(HINSTANCE m, const WCHAR *s, WCHAR **own)
{
	*own = NULL;
	if (!s || !IS_INTRESOURCE(s)) return s;
	WCHAR *b = mem_get(4096 * 2);
	if (b) LoadStringW(m, LOWORD(s), b, 4096);
	*own = b;
	return b;
}

static void copy_text(HWND h, const struct mbox *b)
{
	/* Ctrl+C: what the box says, as text */
	static const WCHAR line[] = L"---------------------------\r\n";
	WCHAR title[256];
	GetWindowTextW(h, title, COUNT(title));
	SIZE_T n = wcslen(title) + (b->p->lpszText ? wcslen(b->p->lpszText) : 0) + 400;
	HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, n * 2);
	WCHAR *s = g ? GlobalLock(g) : NULL;
	if (!s) return;
	wcscat(s, line); wcscat(s, title); wcscat(s, L"\r\n"); wcscat(s, line);
	if (b->p->lpszText) wcscat(s, b->p->lpszText);
	wcscat(s, L"\r\n"); wcscat(s, line);
	for (int i = 0; i < b->n; i++) { for (const WCHAR *l = label_of(b->ids[i]); *l; l++) if (*l != '&') { WCHAR c[2] = { *l, 0 }; wcscat(s, c); } wcscat(s, L"   "); }
	wcscat(s, L"\r\n"); wcscat(s, line);
	GlobalUnlock(g);
	if (OpenClipboard(h)) { EmptyClipboard(); if (!SetClipboardData(CF_UNICODETEXT, g)) GlobalFree(g); CloseClipboard(); } else GlobalFree(g);
}

static INT_PTR CALLBACK box_proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	struct mbox *b = (struct mbox *)GetWindowLongPtrW(h, DWLP_USER);
	switch (m) {
	case WM_INITDIALOG: {
		b = (struct mbox *)lp;
		SetWindowLongPtrW(h, DWLP_USER, lp);
		struct dlg *d = dlg_of(wnd_peek(h));
		RECT r = { 0, 0, b->cx, b->cy };
		AdjustWindowRectEx(&r, (DWORD)GetWindowLongW(h, GWL_STYLE), FALSE, (DWORD)GetWindowLongW(h, GWL_EXSTYLE));
		MONITORINFO mi = { .cbSize = sizeof mi };
		GetMonitorInfoW(b->p->hwndOwner ? MonitorFromWindow(b->p->hwndOwner, MONITOR_DEFAULTTOPRIMARY) : MonitorFromPoint((POINT){ 0, 0 }, MONITOR_DEFAULTTOPRIMARY), &mi);
		SetWindowPos(h, b->p->dwStyle & (MB_TOPMOST | MB_SYSTEMMODAL) ? HWND_TOPMOST : NULL, (mi.rcWork.left + mi.rcWork.right - rc_w(&r)) / 2, (mi.rcWork.top + mi.rcWork.bottom - rc_h(&r)) / 2, rc_w(&r), rc_h(&r), SWP_NOACTIVATE | (b->p->dwStyle & (MB_TOPMOST | MB_SYSTEMMODAL) ? 0 : SWP_NOZORDER));
		if (b->icon) { HWND i = CreateWindowExW(WS_EX_NOPARENTNOTIFY, L"Static", NULL, WS_CHILD | WS_VISIBLE | SS_ICON, b->ic.left, b->ic.top, rc_w(&b->ic), rc_h(&b->ic), h, (HMENU)20, user_module, NULL); SendMessageW(i, STM_SETICON, (WPARAM)b->icon, 0); }
		HWND t = CreateWindowExW(WS_EX_NOPARENTNOTIFY, L"Static", b->p->lpszText, WS_CHILD | WS_VISIBLE | WS_GROUP | SS_NOPREFIX | SS_EDITCONTROL | (b->p->dwStyle & MB_RIGHT ? SS_RIGHT : SS_LEFT), b->text.left, b->text.top, rc_w(&b->text), rc_h(&b->text), h, (HMENU)0xffff, user_module, NULL);
		SendMessageW(t, WM_SETFONT, (WPARAM)b->font, 0);
		int gap = scale(8), x = b->cx - scale(12) - b->n * b->bw - (b->n - 1) * gap;
		HWND f = NULL;
		for (int i = 0; i < b->n; i++, x += b->bw + gap) {
			HWND k = CreateWindowExW(WS_EX_NOPARENTNOTIFY, L"Button", label_of(b->ids[i]), WS_CHILD | WS_VISIBLE | WS_TABSTOP | (i ? 0 : WS_GROUP) | (i == b->def ? BS_DEFPUSHBUTTON : BS_PUSHBUTTON), x, b->cy - b->band + (b->band - b->bh) / 2, b->bw, b->bh, h, (HMENU)(ULONG_PTR)b->ids[i], user_module, NULL);
			SendMessageW(k, WM_SETFONT, (WPARAM)b->font, 0);
			if (i == b->def) { f = k; if (d) d->defid = b->ids[i]; }
		}
		/* no Cancel and more than one answer: it cannot be closed without one */
		BOOL can = b->n == 1;
		for (int i = 0; i < b->n; i++) can |= b->ids[i] == IDCANCEL;
		if (!can) EnableMenuItem(GetSystemMenu(h, FALSE), SC_CLOSE, MF_GRAYED);
		if (b->p->dwContextHelpId) SetWindowContextHelpId(h, (DWORD)b->p->dwContextHelpId);
		if (b->ms != INFINITE) SetTimer(h, 1, b->ms, NULL);
		if (d) d->focus = f;
		if (f) { SetFocus(f); if (d) d->focus = f; }
		return FALSE;
	}
	case WM_ERASEBKGND: if (b) {
		RECT r = { 0, 0, b->cx, b->cy - b->band }, k = { 0, b->cy - b->band, b->cx, b->cy };
		FillRect((HDC)wp, &r, GetSysColorBrush(COLOR_WINDOW));
		FillRect((HDC)wp, &k, GetSysColorBrush(COLOR_3DFACE));
		SetWindowLongPtrW(h, DWLP_MSGRESULT, 1);
		return TRUE;
	} break;
	case WM_CTLCOLORSTATIC: SetBkColor((HDC)wp, GetSysColor(COLOR_WINDOW)); SetTextColor((HDC)wp, GetSysColor(COLOR_WINDOWTEXT)); return (INT_PTR)GetSysColorBrush(COLOR_WINDOW);
	case WM_TIMER: if (wp == 1) { EndDialog(h, 32000); return TRUE; } break;
	case WM_HELP:
		if (b) { HELPINFO i = { sizeof i, HELPINFO_WINDOW, 0, b->p->hwndOwner, b->p->dwContextHelpId, pointer_now }; if (b->p->lpfnMsgBoxCallback) b->p->lpfnMsgBoxCallback(&i); else if (b->p->hwndOwner) SendMessageW(b->p->hwndOwner, WM_HELP, 0, (LPARAM)&i); }
		return TRUE;
	case WM_COPY: if (b) copy_text(h, b); return TRUE;
	case WM_COMMAND: {
		int id = LOWORD(wp);
		if (!b || HIWORD(wp) != BN_CLICKED) return FALSE;
		if (id == IDHELP) { SendMessageW(h, WM_HELP, 0, 0); return TRUE; }
		if (id == IDCANCEL && b->n == 1) id = b->ids[0];
		BOOL there = FALSE;
		for (int i = 0; i < b->n; i++) there |= b->ids[i] == id;
		if (there) EndDialog(h, id);
		return TRUE;
	}
	}
	return FALSE;
}
/* Ctrl+C reaches the button that has the keyboard, so it is caught on the way */
static LRESULT CALLBACK box_keys(int code, WPARAM wp, LPARAM lp)
{
	const MSG *m = (MSG *)lp;
	if (code == MSGF_DIALOGBOX && m->message == WM_KEYDOWN && (m->wParam == 'C' || m->wParam == VK_INSERT) && GetKeyState(VK_CONTROL) < 0) { HWND h = GetAncestor(m->hwnd, GA_ROOT); SendMessageW(h, WM_COPY, 0, 0); return TRUE; }
	return CallNextHookEx(NULL, code, wp, lp);
}

static int message_box(const MSGBOXPARAMSW *p, DWORD ms)
{
	static const BYTE sets[7][3] = { { IDOK }, { IDOK, IDCANCEL }, { IDABORT, IDRETRY, IDIGNORE }, { IDYES, IDNO, IDCANCEL }, { IDYES, IDNO }, { IDRETRY, IDCANCEL }, { IDCANCEL, IDTRYAGAIN, IDCONTINUE } };
	static const BYTE count[7] = { 1, 2, 3, 3, 2, 2, 3 };
	UINT type = p->dwStyle & MB_TYPEMASK;
	WCHAR *own1, *own2;
	if (type > 6) { SetLastError(ERROR_INVALID_MSGBOX_STYLE); return 0; }
	if (p->hwndOwner && !wnd_get(p->hwndOwner)) return 0;
	MSGBOXPARAMSW q = *p;
	q.lpszText = res_text(p->hInstance, p->lpszText, &own1);
	q.lpszCaption = p->lpszCaption ? res_text(p->hInstance, p->lpszCaption, &own2) : (own2 = NULL, L"Error");
	if (!q.lpszText) q.lpszText = L"";
	BYTE ids[4];
	struct mbox b = { .p = &q, .ms = ms, .ids = ids, .n = count[type], .font = gui_font(0) };
	memcpy(ids, sets[type], 3);
	if (p->dwStyle & MB_HELP) ids[b.n++] = IDHELP;
	b.def = (int)(p->dwStyle & MB_DEFMASK) >> 8;
	if (b.def >= b.n) b.def = 0;
	if (!drv) desk_open();
	if (!drv) {
		/* nobody can see it, and nobody has answered: the text goes to the console, the call fails */
		AUTOFREE char *t = ansi_of(CP_UTF8, q.lpszCaption, -1), *s = ansi_of(CP_UTF8, q.lpszText, -1);
		DWORD n;
		HANDLE e = GetStdHandle(STD_ERROR_HANDLE);
		if (e) { WriteFile(e, t, (DWORD)strlen(t), &n, NULL); WriteFile(e, ": ", 2, &n, NULL); WriteFile(e, s, (DWORD)strlen(s), &n, NULL); WriteFile(e, "\n", 1, &n, NULL); }
		mem_put(own1);
		mem_put(own2);
		SetLastError(ERROR_REQUIRES_INTERACTIVE_WINDOWSTATION);
		return 0;
	}
	static const WORD icons[5] = { 0, 32513, 32514, 32515, 32516 };         /* hand, question, exclamation, asterisk */
	UINT ic = (p->dwStyle & MB_ICONMASK) >> 4;
	b.icon = ic == 8 ? LoadIconW(p->hInstance, p->lpszIcon) : ic && ic < 5 ? LoadIconW(NULL, MAKEINTRESOURCEW(icons[ic])) : NULL;

	/* sizes: the text as wide as it is, up to a good part of the screen */
	MONITORINFO mi = { .cbSize = sizeof mi };
	GetMonitorInfoW(MonitorFromPoint((POINT){ 0, 0 }, MONITOR_DEFAULTTOPRIMARY), &mi);
	HDC dc = CreateCompatibleDC(NULL);
	HGDIOBJ of = SelectObject(dc, b.font);
	int is = b.icon ? metric(SM_CXICON) : 0, left = b.icon ? scale(25) + is + scale(9) : scale(12), widest = max(rc_w(&mi.rcWork) * 5 / 8, scale(300)) - left;
	RECT t = { 0, 0, widest, 0 };
	DrawTextW(dc, q.lpszText, -1, &t, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX | DT_EXPANDTABS | DT_EDITCONTROL);
	/* long texts look better in a block that is not as wide as the screen */
	if (t.right > scale(420) && t.bottom <= rc_h(&mi.rcWork) / 3) { RECT u = { 0, 0, max(scale(420), min(widest, t.bottom * 3)), 0 }; DrawTextW(dc, q.lpszText, -1, &u, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX | DT_EXPANDTABS | DT_EDITCONTROL); if (u.bottom < rc_h(&mi.rcWork) * 2 / 3) t = u; }
	int bw = scale(88), bh = scale(26);
	for (int i = 0; i < b.n; i++) { RECT k = { 0, 0, 0, 0 }; DrawTextW(dc, label_of(ids[i]), -1, &k, DT_CALCRECT | DT_SINGLELINE); bw = max(bw, k.right + scale(20)); bh = max(bh, k.bottom + scale(8)); }
	RECT cap = { 0, 0, 0, 0 };
	SelectObject(dc, gui_font(1));
	DrawTextW(dc, q.lpszCaption, -1, &cap, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
	SelectObject(dc, of);
	DeleteDC(dc);
	b.bw = bw;
	b.bh = bh;
	b.band = bh + scale(22);
	int th = t.bottom, top = scale(25);
	b.cx = max(left + t.right + scale(38), b.n * bw + (b.n - 1) * scale(8) + scale(24) + scale(10));
	b.cx = max(b.cx, min((int)cap.right + scale(70), rc_w(&mi.rcWork) / 2));
	b.ic = (RECT){ scale(25), top, scale(25) + is, top + is };
	b.text = (RECT){ left, th < is ? top + (is - th) / 2 : top, b.cx - scale(20), 0 };
	b.text.bottom = b.text.top + th;
	b.cy = max((int)b.text.bottom, is ? (int)b.ic.bottom : 0) + scale(27) + b.band;

	/* an empty template; the controls are made when the window is there */
	struct { DLGTEMPLATE t; WORD menu, cls; WCHAR title[256]; } d = { .t = { WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME | DS_NOIDLEMSG | (p->dwStyle & (MB_SETFOREGROUND | MB_TOPMOST) ? DS_SETFOREGROUND : 0), 0, 0, 0, 0, 10, 10 } };
	wcs_copy(d.title, q.lpszCaption, COUNT(d.title));
	MessageBeep(p->dwStyle & MB_ICONMASK);
	/* a box of a task keeps all windows of the thread from input */
	HWND blocked[128];
	int nb = 0;
	if (p->dwStyle & MB_TASKMODAL && !p->hwndOwner) {
		struct queue *me = queue_get();
		user_lock();
		for (struct wnd *w = desktop->child; w && nb < COUNT(blocked); w = w->next) if (w->q == me && (w->style & (WS_VISIBLE | WS_DISABLED)) == WS_VISIBLE) blocked[nb++] = w->h;
		user_unlock();
		for (int i = 0; i < nb; i++) EnableWindow(blocked[i], FALSE);
	}
	HHOOK hk = SetWindowsHookExW(WH_MSGFILTER, box_keys, NULL, GetCurrentThreadId());
	int r = (int)DialogBoxIndirectParamW(user_module, &d.t, p->hwndOwner, box_proc, (LPARAM)&b);
	UnhookWindowsHookEx(hk);
	for (int i = 0; i < nb; i++) if (wnd_peek(blocked[i])) EnableWindow(blocked[i], TRUE);
	mem_put(own1);
	mem_put(own2);
	return max(r, 0);
}

EXPORT int WINAPI MessageBoxTimeoutW(HWND h, LPCWSTR s, LPCWSTR t, UINT f, WORD lang, DWORD ms) { MSGBOXPARAMSW p = { sizeof p, h, NULL, s, t, f, NULL, 0, NULL, lang }; return message_box(&p, ms); }
EXPORT int WINAPI MessageBoxTimeoutA(HWND h, LPCSTR s, LPCSTR t, UINT f, WORD lang, DWORD ms)
{
	AUTOFREE WCHAR *a = s ? wide_of(CP_ACP, s, -1) : NULL, *b = t ? wide_of(CP_ACP, t, -1) : NULL;
	return MessageBoxTimeoutW(h, a, b, f, lang, ms);
}
EXPORT int WINAPI MessageBoxExW(HWND h, LPCWSTR s, LPCWSTR t, UINT f, WORD lang) { return MessageBoxTimeoutW(h, s, t, f, lang, INFINITE); }
EXPORT int WINAPI MessageBoxExA(HWND h, LPCSTR s, LPCSTR t, UINT f, WORD lang) { return MessageBoxTimeoutA(h, s, t, f, lang, INFINITE); }
EXPORT int WINAPI MessageBoxW(HWND h, LPCWSTR s, LPCWSTR t, UINT f) { return MessageBoxTimeoutW(h, s, t, f, 0, INFINITE); }
EXPORT int WINAPI MessageBoxA(HWND h, LPCSTR s, LPCSTR t, UINT f) { return MessageBoxTimeoutA(h, s, t, f, 0, INFINITE); }
EXPORT int WINAPI MessageBoxIndirectW(const MSGBOXPARAMSW *p) { return p ? message_box(p, INFINITE) : 0; }
EXPORT int WINAPI MessageBoxIndirectA(const MSGBOXPARAMSA *p)
{
	if (!p) return 0;
	MSGBOXPARAMSW q;
	memcpy(&q, p, sizeof q);
	AUTOFREE WCHAR *a = IS_INTRESOURCE(p->lpszText) ? NULL : wide_of(CP_ACP, p->lpszText, -1), *b = IS_INTRESOURCE(p->lpszCaption) ? NULL : wide_of(CP_ACP, p->lpszCaption, -1), *c = IS_INTRESOURCE(p->lpszIcon) ? NULL : wide_of(CP_ACP, p->lpszIcon, -1);
	if (a) q.lpszText = a;
	if (b) q.lpszCaption = b;
	if (c) q.lpszIcon = c;
	return message_box(&q, INFINITE);
}
