/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * prop.c: property sheets: pages, each a dialog of the program, behind tabs or
 * one after another (a wizard). A page is made when it is first shown; pages
 * that were never shown are not asked about anything.
 */
#include "cc.h"
#include <prsht.h>

enum { ID_BACK = 0x3023, ID_NEXT, ID_FINISH, ID_APPLYNOW = 0x3021, ID_TABS = 0x3020 };
struct _PSP { PROPSHEETPAGEW p; BOOL ansi; HWND h; WCHAR *title, *head, *sub; void *name; };
struct sheet {
	PROPSHEETHEADERW c;
	HWND h, tab, ok, cancel, apply, help, back, next, finish;
	HPROPSHEETPAGE *page;
	int n, cur, top;
	BOOL wizard, done, changed, busy, saved;
	INT_PTR result, reboot;
	RECT area;
	WCHAR *title;
};
#define SMALLEST ((DWORD)offsetof(PROPSHEETPAGEW, pszHeaderTitle))

static WCHAR *string(HINSTANCE i, LPCWSTR s, BOOL ansi)
{
	const WCHAR *p;
	if (!s) return NULL;
	if (!IS_INTRESOURCE(s)) return ansi ? wide_of(CP_ACP, (LPCSTR)s, -1) : wcs_dup(s);
	int n = LoadStringW(i, (UINT)(ULONG_PTR)s, (LPWSTR)&p, 0);
	WCHAR *r = n > 0 ? mem_get(((SIZE_T)n + 1) * sizeof(WCHAR)) : NULL;
	if (r) { memcpy(r, p, (SIZE_T)n * sizeof(WCHAR)); r[n] = 0; }
	return r;
}
static UINT page_call(HPROPSHEETPAGE p, UINT m) { return p->p.dwFlags & PSP_USECALLBACK && p->p.pfnCallback ? p->p.pfnCallback(p->h, m, &p->p) : 1; }
static HPROPSHEETPAGE page_new(const PROPSHEETPAGEW *s, BOOL ansi)
{
	if (!s || s->dwSize < SMALLEST) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; }
	HPROPSHEETPAGE p = mem_get(sizeof *p);
	if (!p) return NULL;
	memset(p, 0, sizeof *p);
	memcpy(&p->p, s, min(s->dwSize, sizeof p->p));
	p->ansi = ansi;
	/* the name of its dialog is asked for when it is first shown: the caller's buffer may be gone by then */
	if (!(p->p.dwFlags & PSP_DLGINDIRECT) && !IS_INTRESOURCE(p->p.pszTemplate)) {
		SIZE_T n = ansi ? strlen((LPCSTR)p->p.pszTemplate) + 1 : ((SIZE_T)wcslen(p->p.pszTemplate) + 1) * sizeof(WCHAR);
		p->name = mem_get(n);
		if (!p->name) { mem_put(p); return NULL; }
		p->p.pszTemplate = memcpy(p->name, p->p.pszTemplate, n);
	}
	if (p->p.dwFlags & PSP_USETITLE) p->title = string(p->p.hInstance, p->p.pszTitle, ansi);
	if (p->p.dwFlags & PSP_USEHEADERTITLE) p->head = string(p->p.hInstance, p->p.pszHeaderTitle, ansi);
	if (p->p.dwFlags & PSP_USEHEADERSUBTITLE) p->sub = string(p->p.hInstance, p->p.pszHeaderSubTitle, ansi);
	if (p->p.dwFlags & PSP_USEREFPARENT && p->p.pcRefParent) InterlockedIncrement((LONG *)p->p.pcRefParent);
	page_call(p, PSPCB_ADDREF);
	return p;
}
static void page_free(HPROPSHEETPAGE p)
{
	if (p->h) DestroyWindow(p->h);
	p->h = NULL;
	page_call(p, PSPCB_RELEASE);
	if (p->p.dwFlags & PSP_USEREFPARENT && p->p.pcRefParent) InterlockedDecrement((LONG *)p->p.pcRefParent);
	mem_put(p->title); mem_put(p->head); mem_put(p->sub); mem_put(p->name);
	mem_put(p);
}
EXPORT HPROPSHEETPAGE WINAPI CreatePropertySheetPageW(LPCPROPSHEETPAGEW s) { return page_new(s, FALSE); }
EXPORT HPROPSHEETPAGE WINAPI CreatePropertySheetPageA(LPCPROPSHEETPAGEA s) { return page_new((const PROPSHEETPAGEW *)s, TRUE); }
EXPORT WINBOOL WINAPI DestroyPropertySheetPage(HPROPSHEETPAGE p) { if (!p) return FALSE; page_free(p); return TRUE; }

/* the dialog of a page: how long it is, and a copy that is a child without a frame */
static const DLGTEMPLATE *form(HPROPSHEETPAGE p, DWORD *len)
{
	if (p->p.dwFlags & PSP_DLGINDIRECT) { *len = 0; return p->p.pResource; }
	HRSRC r = p->ansi && !IS_INTRESOURCE(p->p.pszTemplate) ? FindResourceA(p->p.hInstance, (LPCSTR)p->p.pszTemplate, (LPCSTR)RT_DIALOG) : FindResourceW(p->p.hInstance, p->p.pszTemplate, (LPCWSTR)RT_DIALOG);
	if (!r) return NULL;
	*len = SizeofResource(p->p.hInstance, r);
	return LockResource(LoadResource(p->p.hInstance, r));
}
#define IS_EX(t) (((const WORD *)(t))[1] == 0xffff)
static const WORD *past(const WORD *p) { if (*p == 0xffff) return p + 2; while (*p++) ; return p; }
#define ALIGN4(p) ((const WORD *)(((ULONG_PTR)(p) + 3) & ~(ULONG_PTR)3))
static DWORD form_length(const void *t)
{
	const WORD *w = t;
	BOOL ex = IS_EX(t);
	int n = w[ex ? 8 : 4];
	DWORD style = *(const DWORD *)(w + (ex ? 6 : 0));
	w += ex ? 13 : 9;
	w = past(past(past(w)));
	if (style & DS_SETFONT) { w += ex ? 3 : 1; w = past(w); }
	while (n-- > 0) {
		w = ALIGN4(w);
		w += ex ? 12 : 9;
		w = past(past(w));
		w = (const WORD *)((const BYTE *)(w + 1) + *w);
	}
	return (DWORD)((const BYTE *)w - (const BYTE *)t);
}
static SIZE form_size(HPROPSHEETPAGE p)
{
	DWORD n;
	const WORD *t = (const WORD *)form(p, &n);
	return !t ? (SIZE){ 0, 0 } : IS_EX(t) ? (SIZE){ (short)t[11], (short)t[12] } : (SIZE){ (short)t[7], (short)t[8] };
}
static WCHAR *form_title(HPROPSHEETPAGE p)
{
	DWORD n;
	const WORD *t = (const WORD *)form(p, &n);
	if (!t) return NULL;
	t = past(past(t + (IS_EX(t) ? 13 : 9)));
	return *t == 0xffff ? NULL : wcs_dup((const WCHAR *)t);
}

/* programs answer with SetWindowLong too, which writes 32 bits: -1 is then 0xffffffff */
#define SAYS_NO(r) ((LONG)(r) == -1)
static LRESULT tell(struct sheet *s, int i, UINT code, LPARAM l)
{
	PSHNOTIFY n = { { s->h, 0, code }, l };
	HWND h = i >= 0 && i < s->n ? s->page[i]->h : NULL;
	if (!h) return 0;
	SetWindowLongPtrW(h, DWLP_MSGRESULT, 0);
	return SendMessageW(h, WM_NOTIFY, 0, (LPARAM)&n) ? GetWindowLongPtrW(h, DWLP_MSGRESULT) : 0;
}
static BOOL make(struct sheet *s, int i)
{
	HPROPSHEETPAGE p = s->page[i];
	DWORD n;
	if (p->h) return TRUE;
	const DLGTEMPLATE *t = form(p, &n);
	if (!t || !page_call(p, PSPCB_CREATE)) return FALSE;
	if (!n) n = form_length(t);
	AUTOFREE BYTE *b = mem_get(n);
	if (!b) return FALSE;
	memcpy(b, t, n);
	DWORD *st = (DWORD *)(b + (IS_EX(b) ? 12 : 0)), *ex = (DWORD *)(b + (IS_EX(b) ? 8 : 4));
	*st = (*st & ~(DWORD)(WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME | WS_DISABLED | WS_VISIBLE | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | DS_MODALFRAME | DS_CENTER | DS_ABSALIGN)) | WS_CHILD | DS_CONTROL | WS_TABSTOP;
	*ex |= WS_EX_CONTROLPARENT;
	p->h = p->ansi ? CreateDialogIndirectParamA(p->p.hInstance, (void *)b, s->h, p->p.pfnDlgProc, (LPARAM)&p->p) : CreateDialogIndirectParamW(p->p.hInstance, (void *)b, s->h, p->p.pfnDlgProc, (LPARAM)&p->p);
	if (p->h) SetWindowPos(p->h, HWND_TOP, s->area.left, s->area.top, rc_w(&s->area), rc_h(&s->area), SWP_NOACTIVATE | SWP_HIDEWINDOW);
	return p->h != NULL;
}
static int index_of_id(struct sheet *s, LRESULT id) { for (int i = 0; i < s->n; i++) if (!(s->page[i]->p.dwFlags & PSP_DLGINDIRECT) && (LRESULT)(ULONG_PTR)s->page[i]->p.pszTemplate == id) return i; return -1; }
static void caption(struct sheet *s)
{
	if (!s->wizard) return;
	const WCHAR *t = s->cur >= 0 && s->page[s->cur]->title ? s->page[s->cur]->title : s->title;
	SetWindowTextW(s->h, txt(t));
}
static void focus_page(struct sheet *s)
{
	HWND f = s->cur >= 0 ? GetNextDlgTabItem(s->page[s->cur]->h, NULL, FALSE) : NULL;
	if (f) SendMessageW(s->h, WM_NEXTDLGCTL, (WPARAM)f, TRUE);
}
/* page i, or the one it sends us to; a page may refuse to be left and to be shown */
static BOOL show(struct sheet *s, int i, int step)
{
	int was = s->cur, left = s->n + 1;
	if (i < 0 || i >= s->n) return FALSE;
	if (i == was) return TRUE;
	if (was >= 0 && tell(s, was, PSN_KILLACTIVE, 0)) { if (s->tab) SendMessageW(s->tab, TCM_SETCURSEL, was, 0); return FALSE; }
	while (left-- > 0 && i >= 0 && i < s->n) {
		if (!make(s, i)) { i += step; continue; }
		s->cur = i;
		LRESULT r = tell(s, i, PSN_SETACTIVE, 0);
		if (!r) {
			if (was >= 0 && was != i && was < s->n && s->page[was]->h) ShowWindow(s->page[was]->h, SW_HIDE);
			ShowWindow(s->page[i]->h, SW_SHOWNA);
			if (s->tab) SendMessageW(s->tab, TCM_SETCURSEL, i, 0);
			EnableWindow(s->help, !!(s->page[i]->p.dwFlags & PSP_HASHELP));
			caption(s);
			return TRUE;
		}
		if (SAYS_NO(r)) i += step;
		else if ((i = index_of_id(s, r)) < 0) break;
	}
	s->cur = was;
	if (was >= 0) { tell(s, was, PSN_SETACTIVE, 0); if (s->tab) SendMessageW(s->tab, TCM_SETCURSEL, was, 0); }
	return FALSE;
}
static void changed(struct sheet *s, BOOL on) { s->changed = on; if (s->apply) EnableWindow(s->apply, on); }
static BOOL apply(struct sheet *s, BOOL closing)
{
	BOOL again = FALSE;
	if (s->cur >= 0 && tell(s, s->cur, PSN_KILLACTIVE, 0)) return FALSE;
	for (int i = 0; i < s->n; i++) {
		LRESULT r = tell(s, i, PSN_APPLY, closing);
		if (r != PSNRET_INVALID && r != PSNRET_INVALID_NOCHANGEPAGE) continue;
		if (r == PSNRET_INVALID && i != s->cur) { ShowWindow(s->page[s->cur]->h, SW_HIDE); s->cur = -1; show(s, i, 1); }
		else tell(s, s->cur, PSN_SETACTIVE, 0);
		again = TRUE;
		break;
	}
	if (again) return FALSE;
	s->saved = TRUE;
	changed(s, FALSE);
	if (!closing) tell(s, s->cur, PSN_SETACTIVE, 0);
	return TRUE;
}
static void end(struct sheet *s, INT_PTR r) { s->result = r; s->done = TRUE; PostMessageW(s->h, WM_NULL, 0, 0); }
static void cancel(struct sheet *s, BOOL cross)
{
	if (s->cur >= 0 && tell(s, s->cur, PSN_QUERYCANCEL, 0)) return;
	for (int i = 0; i < s->n; i++) tell(s, i, PSN_RESET, cross);
	end(s, s->saved ? 1 : 0);
}
static int tell_program(struct sheet *s, UINT m, LPARAM l) { return s->c.dwFlags & PSH_USECALLBACK && s->c.pfnCallback ? s->c.pfnCallback(s->h, m, l) : 0; }
static void press(struct sheet *s, int id)
{
	LRESULT r;
	int b = id == IDOK ? PSBTN_OK : id == IDCANCEL ? PSBTN_CANCEL : id == ID_APPLYNOW ? PSBTN_APPLYNOW : id == ID_FINISH ? PSBTN_FINISH : -1;
	if (b >= 0) tell_program(s, PSCB_BUTTONPRESSED, b);
	switch (id) {
	case IDOK: if (!s->wizard && apply(s, TRUE)) end(s, 1); break;
	case IDCANCEL: cancel(s, FALSE); break;
	case ID_APPLYNOW: apply(s, FALSE); break;
	case IDHELP: tell(s, s->cur, PSN_HELP, 0); break;
	case ID_BACK: case ID_NEXT:
		r = tell(s, s->cur, id == ID_BACK ? PSN_WIZBACK : PSN_WIZNEXT, 0);
		if (SAYS_NO(r)) break;
		if (show(s, r ? index_of_id(s, r) : s->cur + (id == ID_BACK ? -1 : 1), id == ID_BACK ? -1 : 1)) focus_page(s);
		break;
	case ID_FINISH: if (!tell(s, s->cur, PSN_WIZFINISH, 0)) end(s, 1); break;
	}
}
static void default_button(struct sheet *s, HWND b) { SendMessageW(s->h, DM_SETDEFID, (WPARAM)GetDlgCtrlID(b), 0); }
static void wizard_buttons(struct sheet *s, DWORD f)
{
	if (!s->wizard) return;
	BOOL fin = !!(f & (PSWIZB_FINISH | PSWIZB_DISABLEDFINISH));
	EnableWindow(s->back, !!(f & PSWIZB_BACK));
	EnableWindow(s->next, !!(f & PSWIZB_NEXT));
	EnableWindow(s->finish, !(f & PSWIZB_DISABLEDFINISH));
	ShowWindow(s->next, fin ? SW_HIDE : SW_SHOWNA);
	ShowWindow(s->finish, fin ? SW_SHOWNA : SW_HIDE);
	default_button(s, fin ? s->finish : s->next);
}
static BOOL add(struct sheet *s, int i, HPROPSHEETPAGE p)
{
	HPROPSHEETPAGE *n = p ? mem_get(sizeof *n * (SIZE_T)(s->n + 1)) : NULL;
	if (!n) return FALSE;
	if (i < 0 || i > s->n) i = s->n;
	memcpy(n, s->page, sizeof *n * (SIZE_T)i);
	n[i] = p;
	memcpy(n + i + 1, s->page + i, sizeof *n * (SIZE_T)(s->n - i));
	mem_put(s->page);
	s->page = n;
	s->n++;
	if (s->cur >= i) s->cur++;
	if (s->tab) {
		AUTOFREE WCHAR *t = p->title ? NULL : form_title(p);
		TCITEMW it = { .mask = TCIF_TEXT, .pszText = (WCHAR *)txt(p->title ? p->title : t) };
		SendMessageW(s->tab, TCM_INSERTITEMW, i, (LPARAM)&it);
	}
	return TRUE;
}
static void drop(struct sheet *s, int i)
{
	if (i < 0 || i >= s->n) return;
	HPROPSHEETPAGE p = s->page[i];
	if (i == s->cur && !show(s, i + 1, 1) && !show(s, i - 1, -1)) s->cur = -1;
	memmove(s->page + i, s->page + i + 1, sizeof *s->page * (SIZE_T)(s->n - i - 1));
	s->n--;
	if (s->cur > i) s->cur--;
	if (s->tab) { SendMessageW(s->tab, TCM_DELETEITEM, i, 0); SendMessageW(s->tab, TCM_SETCURSEL, s->cur, 0); }
	page_free(p);
}
static int index_of(struct sheet *s, HPROPSHEETPAGE p, WPARAM i) { for (int k = 0; p && k < s->n; k++) if (s->page[k] == p) return k; return p ? -1 : (int)i; }
static HWND button(struct sheet *s, const WCHAR *t, int id, HFONT f, BOOL def)
{
	HWND h = CreateWindowExW(0, L"Button", t, WS_CHILD | WS_VISIBLE | WS_TABSTOP | (def ? BS_DEFPUSHBUTTON : BS_PUSHBUTTON), 0, 0, 0, 0, s->h, (HMENU)(ULONG_PTR)id, self, NULL);
	SendMessageW(h, WM_SETFONT, (WPARAM)f, 0);
	return h;
}
static void set_title(struct sheet *s, HINSTANCE i, LPCWSTR t, BOOL ansi, BOOL prop)
{
	WCHAR *w = string(i, t, ansi);
	if (prop && w) { SIZE_T n = (SIZE_T)wcslen(w); WCHAR *x = mem_get((n + 12) * sizeof(WCHAR)); if (x) { memcpy(x, w, n * sizeof(WCHAR)); memcpy(x + n, L" Properties", 24); mem_put(w); w = x; } }
	mem_put(s->title);
	s->title = w;
	SetWindowTextW(s->h, txt(w));
	caption(s);
}
/* the pages decide how large the sheet is */
static void lay(struct sheet *s, BOOL place)
{
	RECT m = { 0, 0, 0, 0 }, g = { 7, 7, 50, 14 }, u = { 4, 6, 0, 0 };
	for (int i = 0; i < s->n; i++) { SIZE z = form_size(s->page[i]); m.right = max(m.right, z.cx); m.bottom = max(m.bottom, z.cy); }
	MapDialogRect(s->h, &m); MapDialogRect(s->h, &g); MapDialogRect(s->h, &u);
	int x = s->tab ? g.left : 0, y = s->tab ? g.top : 0, gap = u.left, bw = g.right, bh = g.bottom;
	RECT t = m;
	if (s->tab) SendMessageW(s->tab, TCM_ADJUSTRECT, TRUE, (LPARAM)&t);
	int w = rc_w(&t), hh = rc_h(&t), least = 4 * bw + 3 * gap;
	if (w < least) { m.right += least - w; w = least; }
	s->area = (RECT){ x - t.left, y - t.top, x - t.left + m.right, y - t.top + m.bottom };
	SetWindowPos(s->tab, HWND_BOTTOM, x, y, w, hh, SWP_NOACTIVATE);
	int cw = w + 2 * x, by = y + hh + u.top + (s->tab ? 0 : u.top), ch = by + bh + g.top;
	HWND b[] = { s->help, s->apply, s->cancel, s->ok, s->finish, s->back };
	int bx = cw - g.left - bw;
	for (int i = 0; i < COUNT(b); i++) {
		if (!b[i]) continue;
		SetWindowPos(b[i], NULL, bx, by, bw, bh, SWP_NOZORDER | SWP_NOACTIVATE);
		if (b[i] == s->finish) SetWindowPos(s->next, NULL, bx, by, bw, bh, SWP_NOZORDER | SWP_NOACTIVATE);
		bx -= bw + (b[i] == s->finish ? 0 : gap);
	}
	RECT r = { 0, 0, cw, ch }, o = { 0 };
	AdjustWindowRectEx(&r, style_of(s->h), FALSE, (DWORD)GetWindowLongPtrW(s->h, GWL_EXSTYLE));
	HWND p = s->c.hwndParent;
	if (!p || !IsWindowVisible(p) || !GetWindowRect(p, &o)) SystemParametersInfoW(SPI_GETWORKAREA, 0, &o, 0);
	SetWindowPos(s->h, NULL, max(0, (o.left + o.right - rc_w(&r)) / 2), max(0, (o.top + o.bottom - rc_h(&r)) / 2), rc_w(&r), rc_h(&r), SWP_NOZORDER | SWP_NOACTIVATE | (place ? 0 : SWP_NOMOVE));
	for (int i = 0; i < s->n; i++) if (s->page[i]->h) SetWindowPos(s->page[i]->h, NULL, s->area.left, s->area.top, rc_w(&s->area), rc_h(&s->area), SWP_NOZORDER | SWP_NOACTIVATE);
}
static BOOL key(struct sheet *s, MSG *m)
{
	if (m->message == WM_KEYDOWN && GetKeyState(VK_CONTROL) < 0 && (m->wParam == VK_TAB || m->wParam == VK_PRIOR || m->wParam == VK_NEXT) && !s->wizard && s->n > 1 && (m->hwnd == s->h || IsChild(s->h, m->hwnd))) {
		int d = m->wParam == VK_PRIOR || (m->wParam == VK_TAB && GetKeyState(VK_SHIFT) < 0) ? -1 : 1;
		if (show(s, (s->cur + d + s->n) % s->n, d)) focus_page(s);
		return TRUE;
	}
	return IsDialogMessageW(s->h, m);
}
static INT_PTR CALLBACK proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	struct sheet *s = (struct sheet *)GetWindowLongPtrW(h, DWLP_USER);
	LRESULT r = 0;
	if (m == WM_INITDIALOG) { SetWindowLongPtrW(h, DWLP_USER, lp); ((struct sheet *)lp)->h = h; return FALSE; }
	if (!s) return FALSE;
	switch (m) {
	case WM_COMMAND: if (HIWORD(wp) > 1) return FALSE; press(s, LOWORD(wp)); return TRUE;
	case WM_SYSCOMMAND: if ((wp & 0xfff0) != SC_CLOSE) return FALSE; cancel(s, TRUE); return TRUE;
	case WM_CLOSE: cancel(s, TRUE); return TRUE;
	case WM_NOTIFY:
		if (((NMHDR *)lp)->hwndFrom != s->tab || !s->tab || ((NMHDR *)lp)->code != TCN_SELCHANGE) return FALSE;
		show(s, (int)SendMessageW(s->tab, TCM_GETCURSEL, 0, 0), 1);
		return TRUE;
	case WM_DESTROY:
		/* all windows first: a page may still ask about the others while it goes */
		for (int i = 0; i < s->n; i++) { HPROPSHEETPAGE p = s->page[i]; if (p->h) DestroyWindow(p->h); if (i < s->n && s->page[i] == p) p->h = NULL; }
		for (int i = 0; i < s->n; i++) page_free(s->page[i]);
		mem_put(s->page); mem_put(s->title);
		SetWindowLongPtrW(h, DWLP_USER, 0);
		if (s->c.dwFlags & PSH_MODELESS) mem_put(s); else { s->n = 0; s->page = NULL; s->title = NULL; s->done = TRUE; }
		return TRUE;
	case PSM_SETCURSEL: r = show(s, index_of(s, (HPROPSHEETPAGE)lp, wp), 1); break;
	case PSM_SETCURSELID: r = show(s, index_of_id(s, lp), 1); break;
	case PSM_REMOVEPAGE: drop(s, index_of(s, (HPROPSHEETPAGE)lp, wp)); break;
	case PSM_ADDPAGE: r = add(s, s->n, (HPROPSHEETPAGE)lp); break;
	case PSM_INSERTPAGE: r = add(s, wp > 0xffff ? index_of(s, (HPROPSHEETPAGE)wp, 0) + 1 : (int)wp, (HPROPSHEETPAGE)lp); break;
	case PSM_CHANGED: changed(s, TRUE); break;
	case PSM_UNCHANGED: changed(s, FALSE); break;
	case PSM_RESTARTWINDOWS: if (!s->reboot) s->reboot = ID_PSRESTARTWINDOWS; break;
	case PSM_REBOOTSYSTEM: s->reboot = ID_PSREBOOTSYSTEM; break;
	case PSM_CANCELTOCLOSE: SetWindowTextW(s->ok, L"Close"); EnableWindow(s->cancel, FALSE); break;
	case PSM_QUERYSIBLINGS:
		for (int i = 0; i < s->n && !r; i++) if (s->page[i]->h) { SetWindowLongPtrW(s->page[i]->h, DWLP_MSGRESULT, 0); if (SendMessageW(s->page[i]->h, m, wp, lp)) r = GetWindowLongPtrW(s->page[i]->h, DWLP_MSGRESULT); }
		break;
	case PSM_APPLY: r = apply(s, FALSE); break;
	case PSM_SETTITLEW: case PSM_SETTITLEA: set_title(s, s->c.hInstance, (LPCWSTR)lp, m == PSM_SETTITLEA, wp & PSH_PROPTITLE); break;
	case PSM_SETWIZBUTTONS: wizard_buttons(s, (DWORD)lp); break;
	case PSM_SETFINISHTEXTW: case PSM_SETFINISHTEXTA: {
		AUTOFREE WCHAR *w = string(NULL, (LPCWSTR)lp, m == PSM_SETFINISHTEXTA);
		if (w) SetWindowTextW(s->finish, w);
		ShowWindow(s->back, SW_HIDE);
		wizard_buttons(s, PSWIZB_FINISH);
		break;
	}
	case PSM_PRESSBUTTON: { static const int id[] = { ID_BACK, ID_NEXT, ID_FINISH, IDOK, ID_APPLYNOW, IDCANCEL, IDHELP }; if (wp < COUNT(id)) press(s, id[wp]); break; }
	case PSM_GETTABCONTROL: r = (LRESULT)s->tab; break;
	case PSM_ISDIALOGMESSAGE: r = key(s, (MSG *)lp); break;
	case PSM_GETCURRENTPAGEHWND: r = s->done || s->cur < 0 ? 0 : (LRESULT)s->page[s->cur]->h; break;
	case PSM_HWNDTOINDEX: r = -1; for (int i = 0; i < s->n; i++) if (wp && s->page[i]->h == (HWND)wp) r = i; break;
	case PSM_INDEXTOHWND: r = wp < (WPARAM)s->n ? (LRESULT)s->page[wp]->h : 0; break;
	case PSM_PAGETOINDEX: r = lp ? index_of(s, (HPROPSHEETPAGE)lp, 0) : -1; break;
	case PSM_INDEXTOPAGE: r = wp < (WPARAM)s->n ? (LRESULT)s->page[wp] : 0; break;
	case PSM_IDTOINDEX: r = index_of_id(s, lp); break;
	case PSM_INDEXTOID: r = wp < (WPARAM)s->n && !(s->page[wp]->p.dwFlags & PSP_DLGINDIRECT) ? (LRESULT)(ULONG_PTR)s->page[wp]->p.pszTemplate : 0; break;
	case PSM_GETRESULT: r = s->result > 0 && s->reboot ? s->reboot : s->result; break;
	case PSM_RECALCPAGESIZES: lay(s, FALSE); r = TRUE; break;
	default: return FALSE;
	}
	SetWindowLongPtrW(h, DWLP_MSGRESULT, r);
	return TRUE;
}
static INT_PTR sheet(const PROPSHEETHEADERW *c, BOOL ansi)
{
	struct __attribute__((packed, aligned(4))) { DLGTEMPLATE t; WORD menu, cls, title, pt; WCHAR font[13]; } frame = { { WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME | DS_SETFONT | DS_3DLOOK, WS_EX_CONTROLPARENT, 0, 0, 0, 100, 100 }, 0, 0, 0, 8, L"MS Shell Dlg" };
	if (!c || c->dwSize < offsetof(PROPSHEETHEADERW, hbmWatermark) || (c->nPages && !c->phpage)) { SetLastError(ERROR_INVALID_PARAMETER); return -1; }
	struct sheet *s = mem_get(sizeof *s);
	if (!s) return -1;
	memset(s, 0, sizeof *s);
	memcpy(&s->c, c, min(c->dwSize, sizeof s->c));
	DWORD f = c->dwFlags;
	BOOL modeless = !!(f & PSH_MODELESS);
	s->cur = -1;
	s->wizard = !!(f & (PSH_WIZARD | PSH_WIZARD97 | PSH_WIZARD_LITE));
	InitCommonControls();
	tell_program(s, PSCB_PRECREATE, (LPARAM)&frame);          /* it may change the style */
	if (!CreateDialogIndirectParamW(self, (const DLGTEMPLATE *)(const void *)&frame, c->hwndParent, proc, (LPARAM)s)) { mem_put(s); return -1; }
	HFONT font = (HFONT)SendMessageW(s->h, WM_GETFONT, 0, 0);
	if (!s->wizard) {
		s->tab = CreateWindowExW(0, WC_TABCONTROLW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_CLIPSIBLINGS | TCS_MULTILINE, 0, 0, 0, 0, s->h, (HMENU)ID_TABS, self, NULL);
		SendMessageW(s->tab, WM_SETFONT, (WPARAM)font, 0);
		s->ok = button(s, L"OK", IDOK, font, TRUE);
	} else {
		s->back = button(s, L"< &Back", ID_BACK, font, FALSE);
		s->next = button(s, L"&Next >", ID_NEXT, font, TRUE);
		s->finish = button(s, L"Finish", ID_FINISH, font, FALSE);
	}
	s->cancel = button(s, L"Cancel", IDCANCEL, font, FALSE);
	if (!s->wizard && !(f & PSH_NOAPPLYNOW)) { s->apply = button(s, L"&Apply", ID_APPLYNOW, font, FALSE); EnableWindow(s->apply, FALSE); }
	if (f & PSH_HASHELP) s->help = button(s, L"Help", IDHELP, font, FALSE);
	set_title(s, c->hInstance, c->pszCaption, ansi, f & PSH_PROPTITLE);
	HICON ic = f & PSH_USEHICON ? c->hIcon : f & PSH_USEICONID ? LoadIconW(c->hInstance, c->pszIcon) : NULL;
	if (ic) SendMessageW(s->h, WM_SETICON, ICON_SMALL, (LPARAM)ic);
	const BYTE *q = (const BYTE *)c->ppsp;
	for (UINT i = 0; i < c->nPages; i++) {
		HPROPSHEETPAGE p = f & PSH_PROPSHEETPAGE ? page_new((const PROPSHEETPAGEW *)q, ansi) : c->phpage[i];
		if (f & PSH_PROPSHEETPAGE) q += ((const PROPSHEETPAGEW *)q)->dwSize;
		if (p) add(s, s->n, p);
	}
	tell_program(s, PSCB_INITIALIZED, 0);
	lay(s, TRUE);
	for (int i = 0; i < s->n; i++) if (s->page[i]->p.dwFlags & PSP_PREMATURE) make(s, i);
	int first = (int)c->nStartPage;
	if (f & PSH_USEPSTARTPAGE) {
		first = 0;
		for (int i = 0; i < s->n; i++) { AUTOFREE WCHAR *t = string(c->hInstance, c->pStartPage, ansi); if (t && s->page[i]->title && !wcscmp(t, s->page[i]->title)) first = i; }
	}
	if (s->wizard) wizard_buttons(s, PSWIZB_BACK | PSWIZB_NEXT);
	if (first < 0 || first >= s->n) first = 0;
	if (!show(s, first, 1)) { DestroyWindow(s->h); if (!modeless) mem_put(s); return -1; }
	ShowWindow(s->h, SW_SHOW);
	focus_page(s);
	if (modeless) return (INT_PTR)s->h;

	HWND owner = c->hwndParent ? GetAncestor(c->hwndParent, GA_ROOT) : NULL;
	BOOL off = owner && IsWindowEnabled(owner);
	MSG m;
	if (off) EnableWindow(owner, FALSE);
	while (!s->done) {
		BOOL got = GetMessageW(&m, NULL, 0, 0);
		if (got <= 0) { if (!got) PostQuitMessage((int)m.wParam); s->result = got ? -1 : 0; break; }
		if (!key(s, &m)) { TranslateMessage(&m); DispatchMessageW(&m); }
	}
	if (off) EnableWindow(owner, TRUE);
	INT_PTR r = s->result > 0 && s->reboot ? s->reboot : s->result;
	if (IsWindow(s->h)) DestroyWindow(s->h);
	mem_put(s);
	return r;
}
EXPORT INT_PTR WINAPI PropertySheetW(LPCPROPSHEETHEADERW c) { return sheet(c, FALSE); }
EXPORT INT_PTR WINAPI PropertySheetA(LPCPROPSHEETHEADERA c) { return sheet((const PROPSHEETHEADERW *)c, TRUE); }
