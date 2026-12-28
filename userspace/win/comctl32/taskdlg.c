/* SPDX-License-Identifier: EUPL-1.2 */
/* taskdlg.c: TaskDialog: a question with a headline, laid out from what it is given */
#include "cc.h"

enum { ID_CHECK = 0x7001, ID_MORE, ID_MAIN, ID_TEXT, ID_EXTRA, ID_FOOT, ID_BAR, ID_RADIO0 = 0x7100 };
struct ask {
	const TASKDIALOGCONFIG *c;
	HWND h, main, text, extra, foot, check, more, bar;
	HFONT font, big;
	HICON icon, ficon;
	BOOL checked, open, bye;
	int button, radio, footy, w;
	DWORD start;
	HWND btn[32]; int bid[32], nbtn; HWND rad[16]; int rid[16], nrad;
};
static const WCHAR key[] = L"Ranix.TaskDialog";
static LRESULT call(struct ask *t, UINT m, WPARAM wp, LPARAM lp) { return t->c->pfCallback ? t->c->pfCallback(t->h, m, wp, lp, t->c->lpCallbackData) : S_OK; }
static WCHAR *string(HINSTANCE i, PCWSTR s)
{
	const WCHAR *p;
	if (!s) return NULL;
	if (!IS_INTRESOURCE(s)) return wcs_dup(s);
	int n = LoadStringW(i, (UINT)(ULONG_PTR)s, (LPWSTR)&p, 0);
	WCHAR *r = n > 0 ? mem_get(((SIZE_T)n + 1) * sizeof(WCHAR)) : NULL;
	if (r) { memcpy(r, p, (SIZE_T)n * sizeof(WCHAR)); r[n] = 0; }
	return r;
}
static HICON picture(HINSTANCE i, PCWSTR s, int k)
{
	HICON r = NULL;
	if (s == TD_WARNING_ICON) s = (PCWSTR)IDI_WARNING, i = NULL;
	else if (s == TD_ERROR_ICON) s = (PCWSTR)IDI_ERROR, i = NULL;
	else if (s == TD_INFORMATION_ICON) s = (PCWSTR)IDI_INFORMATION, i = NULL;
	else if (s == TD_SHIELD_ICON) s = (PCWSTR)IDI_SHIELD, i = NULL;
	if (s) LoadIconWithScaleDown(i, s, k, k, &r);
	return r;
}
static HWND label(struct ask *t, PCWSTR s, int id, HFONT f)
{
	AUTOFREE WCHAR *w = string(t->c->hInstance, s);
	if (!w || !*w) return NULL;
	HWND h = CreateWindowExW(0, t->c->dwFlags & TDF_ENABLE_HYPERLINKS && id != ID_MAIN ? WC_LINK : L"Static", w, WS_CHILD | WS_VISIBLE | (t->c->dwFlags & TDF_ENABLE_HYPERLINKS && id != ID_MAIN ? WS_TABSTOP : SS_NOPREFIX | SS_LEFT), 0, 0, 0, 0, t->h, (HMENU)(ULONG_PTR)id, self, NULL);
	SendMessageW(h, WM_SETFONT, (WPARAM)f, 0);
	return h;
}
static int tall(HWND h, HFONT f, int w)
{
	WCHAR b[4096], *d = b;
	RECT r = { 0, 0, w, 0 };
	if (!h) return 0;
	GetWindowTextW(h, b, COUNT(b));
	/* tags are not seen */
	BOOL link = FALSE;
	WCHAR cls[32];
	if (GetClassNameW(h, cls, COUNT(cls)) && !_wcsicmp(cls, WC_LINK)) link = TRUE;
	if (link) { BOOL in = FALSE; for (const WCHAR *s = b; *s; s++) { if (*s == '<') in = TRUE; if (!in) *d++ = *s; if (*s == '>') in = FALSE; } *d = 0; }
	HDC dc = GetDC(h);
	HGDIOBJ o = SelectObject(dc, f);
	DrawTextW(dc, b, -1, &r, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX | DT_EXPANDTABS);
	SelectObject(dc, o);
	ReleaseDC(h, dc);
	return r.bottom;
}
static int wide(HWND h, HFONT f) { WCHAR b[1024]; GetWindowTextW(h, b, COUNT(b)); return text_size(f, b, -1).cx; }
static BOOL links(const struct ask *t) { return (t->c->dwFlags & (TDF_USE_COMMAND_LINKS | TDF_USE_COMMAND_LINKS_NO_ICON)) != 0; }
static void put(HWND h, int x, int y, int w, int hh) { if (h) SetWindowPos(h, NULL, x, y, w, hh, SWP_NOZORDER | SWP_NOACTIVATE); }
static void layout(struct ask *t, BOOL first)
{
	int m = scale(11), x = m + (t->icon ? scale(32) + m : 0), bw = scale(75), bh = scale(23), row = 0, w = scale(340), y = m;
	int own = links(t) ? (int)t->c->cButtons : 0;
	for (int i = own; i < t->nbtn; i++) row += max(bw, wide(t->btn[i], t->font) + scale(20)) + scale(8);
	if (t->c->cxWidth) w = MulDiv((int)t->c->cxWidth, LOWORD(GetDialogBaseUnits()), 4);
	else {
		int most = scale(560);
		if (t->main) w = max(w, min(most, wide(t->main, t->big) + x + m));
		if (t->text) w = max(w, min(scale(460), wide(t->text, t->font) + x + m));
		for (int i = 0; i < t->nbtn; i++) if (i < own) w = max(w, min(most, wide(t->btn[i], t->font) + x + m + scale(50)));
	}
	w = max(w, row + m * 2 + (t->check ? wide(t->check, t->font) + scale(40) : 0));
	int tw = w - x - m, k;
	if (t->main) { k = tall(t->main, t->big, tw); put(t->main, x, y, tw, k); y += k + m; }
	if (t->text) { k = tall(t->text, t->font, tw); put(t->text, x, y, tw, k); y += k + m; }
	BOOL below = t->c->dwFlags & TDF_EXPAND_FOOTER_AREA;
	if (t->extra) ShowWindow(t->extra, t->open ? SW_SHOWNA : SW_HIDE);
	if (t->extra && !below && t->open) { k = tall(t->extra, t->font, tw); put(t->extra, x, y, tw, k); y += k + m; }
	if (t->icon) y = max(y, m + scale(32) + m);
	if (t->bar) { put(t->bar, x, y, tw, scale(15)); y += scale(15) + m; }
	for (int i = 0; i < t->nrad; i++) { put(t->rad[i], x, y, tw, scale(20)); y += scale(22); }
	if (t->nrad) y += scale(6);
	for (int i = 0; i < own; i++) { SIZE z = { tw, 0 }; k = SendMessageW(t->btn[i], BCM_GETIDEALSIZE, 0, (LPARAM)&z) && z.cy > bh ? (int)z.cy : scale(41); put(t->btn[i], x, y, tw, k); y += k + scale(2); }
	if (own) y += scale(6);
	t->footy = y;
	if (t->nbtn > own || t->check || t->more) {
		int by = y + scale(9), left = by, bx = w - m;
		for (int i = t->nbtn - 1; i >= own; i--) { k = max(bw, wide(t->btn[i], t->font) + scale(20)); bx -= k; put(t->btn[i], bx, by, k, bh); bx -= scale(8); }
		if (t->more) { put(t->more, m, left, min(wide(t->more, t->font) + scale(24), bx - m), bh); left += bh + scale(4); }
		if (t->check) { put(t->check, m, left, max(bx - m, scale(60)), bh); left += bh + scale(4); }
		y = max(by + bh, left - scale(4)) + scale(9);
	}
	if (t->foot) { int fx = m + (t->ficon ? scale(16) + scale(6) : 0); y += scale(6); k = tall(t->foot, t->font, w - fx - m); put(t->foot, fx, y, w - fx - m, k); y += max(k, scale(16)) + scale(8); }
	if (t->extra && below && t->open) { k = tall(t->extra, t->font, w - 2 * m); put(t->extra, m, y, w - 2 * m, k); y += k + m; }
	RECT r = { 0, 0, w, y }, o;
	AdjustWindowRectEx(&r, style_of(t->h), FALSE, (DWORD)GetWindowLongPtrW(t->h, GWL_EXSTYLE));
	int ww = rc_w(&r), hh = rc_h(&r);
	if (!first) { SetWindowPos(t->h, NULL, 0, 0, ww, hh, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE); InvalidateRect(t->h, NULL, TRUE); return; }
	HWND p = t->c->hwndParent && t->c->dwFlags & TDF_POSITION_RELATIVE_TO_WINDOW ? t->c->hwndParent : NULL;
	if (p) GetWindowRect(p, &o); else SystemParametersInfoW(SPI_GETWORKAREA, 0, &o, 0);
	SetWindowPos(t->h, NULL, max(0, (int)(o.left + o.right - ww) / 2), max(0, (int)(o.top + o.bottom - hh) / 2), ww, hh, SWP_NOZORDER | SWP_NOACTIVATE);
}
static HWND add_button(struct ask *t, int id, const WCHAR *s, DWORD st)
{
	if (t->nbtn == COUNT(t->btn)) return NULL;
	AUTOFREE WCHAR *w = wcs_dup(s);
	WCHAR *note = w && (st & 0xf) >= BS_COMMANDLINK ? wcschr(w, '\n') : NULL;
	if (note) *note++ = 0;
	HWND b = CreateWindowExW(0, L"Button", w, WS_CHILD | WS_VISIBLE | WS_TABSTOP | st, 0, 0, 0, 0, t->h, (HMENU)(ULONG_PTR)(UINT)id, self, NULL);
	SendMessageW(b, WM_SETFONT, (WPARAM)t->font, 0);
	if (note) SendMessageW(b, BCM_SETNOTE, 0, (LPARAM)note);
	t->btn[t->nbtn] = b;
	t->bid[t->nbtn++] = id;
	return b;
}
static HWND by_id(const struct ask *t, int id) { for (int i = 0; i < t->nbtn; i++) if (t->bid[i] == id) return t->btn[i]; return NULL; }
static void press(struct ask *t, int id) { HWND h = t->h; if (call(t, TDN_BUTTON_CLICKED, (WPARAM)id, 0) == S_FALSE || !IsWindow(h)) return; t->button = id; t->bye = TRUE; EndDialog(h, id); }
static void begin(struct ask *t)
{
	const TASKDIALOGCONFIG *c = t->c;
	NONCLIENTMETRICSW n = { .cbSize = sizeof n };
	SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof n, &n, 0);
	t->font = CreateFontIndirectW(&n.lfMessageFont);
	n.lfMessageFont.lfHeight = -scale(16);
	t->big = CreateFontIndirectW(&n.lfMessageFont);
	t->icon = c->dwFlags & TDF_USE_HICON_MAIN ? CopyIcon(c->hMainIcon) : picture(c->hInstance, c->pszMainIcon, scale(32));
	t->ficon = c->dwFlags & TDF_USE_HICON_FOOTER ? CopyIcon(c->hFooterIcon) : picture(c->hInstance, c->pszFooterIcon, scale(16));
	AUTOFREE WCHAR *title = string(c->hInstance, c->pszWindowTitle);
	WCHAR path[MAX_PATH];
	if (title) SetWindowTextW(t->h, title); else { GetModuleFileNameW(NULL, path, COUNT(path)); WCHAR *s = wcsrchr(path, '\\'); SetWindowTextW(t->h, s ? s + 1 : path); }
	t->main = label(t, c->pszMainInstruction, ID_MAIN, t->big);
	t->text = label(t, c->pszContent, ID_TEXT, t->font);
	t->extra = label(t, c->pszExpandedInformation, ID_EXTRA, t->font);
	t->open = t->extra && c->dwFlags & TDF_EXPANDED_BY_DEFAULT;
	if (c->dwFlags & (TDF_SHOW_PROGRESS_BAR | TDF_SHOW_MARQUEE_PROGRESS_BAR)) t->bar = CreateWindowExW(0, PROGRESS_CLASSW, NULL, WS_CHILD | WS_VISIBLE | (c->dwFlags & TDF_SHOW_MARQUEE_PROGRESS_BAR ? PBS_MARQUEE : 0), 0, 0, 0, 0, t->h, (HMENU)ID_BAR, self, NULL);
	for (UINT i = 0; i < c->cRadioButtons && t->nrad < COUNT(t->rad); i++) {
		AUTOFREE WCHAR *s = string(c->hInstance, c->pRadioButtons[i].pszButtonText);
		HWND b = CreateWindowExW(0, L"Button", s, WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON | (i ? 0 : WS_GROUP | WS_TABSTOP), 0, 0, 0, 0, t->h, (HMENU)(ULONG_PTR)(ID_RADIO0 + i), self, NULL);
		SendMessageW(b, WM_SETFONT, (WPARAM)t->font, 0);
		t->rad[t->nrad] = b;
		t->rid[t->nrad++] = c->pRadioButtons[i].nButtonID;
	}
	if (t->nrad && !(c->dwFlags & TDF_NO_DEFAULT_RADIO_BUTTON)) { int d = 0; for (int i = 0; i < t->nrad; i++) if (t->rid[i] == c->nDefaultRadioButton) d = i; SendMessageW(t->rad[d], BM_SETCHECK, BST_CHECKED, 0); t->radio = t->rid[d]; }
	for (UINT i = 0; i < c->cButtons; i++) { AUTOFREE WCHAR *s = string(c->hInstance, c->pButtons[i].pszButtonText); add_button(t, c->pButtons[i].nButtonID, s ? s : L"", (i ? 0u : (DWORD)WS_GROUP) | (links(t) ? BS_COMMANDLINK : BS_PUSHBUTTON)); }
	static const struct { int f, id; const WCHAR *s; } std[] = { { TDCBF_OK_BUTTON, IDOK, L"OK" }, { TDCBF_YES_BUTTON, IDYES, L"&Yes" }, { TDCBF_NO_BUTTON, IDNO, L"&No" }, { TDCBF_RETRY_BUTTON, IDRETRY, L"&Retry" }, { TDCBF_CANCEL_BUTTON, IDCANCEL, L"Cancel" }, { TDCBF_CLOSE_BUTTON, IDCLOSE, L"&Close" } };
	for (int i = 0; i < COUNT(std); i++) if (c->dwCommonButtons & std[i].f) add_button(t, std[i].id, std[i].s, BS_PUSHBUTTON);
	if (!t->nbtn) add_button(t, IDOK, L"OK", BS_PUSHBUTTON);
	if (c->pszVerificationText) {
		AUTOFREE WCHAR *s = string(c->hInstance, c->pszVerificationText);
		t->check = CreateWindowExW(0, L"Button", s, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX, 0, 0, 0, 0, t->h, (HMENU)ID_CHECK, self, NULL);
		SendMessageW(t->check, WM_SETFONT, (WPARAM)t->font, 0);
		t->checked = (c->dwFlags & TDF_VERIFICATION_FLAG_CHECKED) != 0;
		SendMessageW(t->check, BM_SETCHECK, t->checked, 0);
	}
	if (t->extra) {
		AUTOFREE WCHAR *s = string(c->hInstance, t->open ? c->pszExpandedControlText : c->pszCollapsedControlText);
		t->more = CreateWindowExW(0, L"Button", s ? s : t->open ? L"Hide details" : L"See details", WS_CHILD | WS_VISIBLE | WS_TABSTOP, 0, 0, 0, 0, t->h, (HMENU)ID_MORE, self, NULL);
		SendMessageW(t->more, WM_SETFONT, (WPARAM)t->font, 0);
	}
	t->foot = label(t, c->pszFooter, ID_FOOT, t->font);
	layout(t, TRUE);
	HWND d = by_id(t, c->nDefaultButton);
	if (!d) d = t->btn[0];
	SendMessageW(t->h, DM_SETDEFID, (WPARAM)GetDlgCtrlID(d), 0);
	SetFocus(d);
	if (c->dwFlags & TDF_CALLBACK_TIMER) { t->start = GetTickCount(); SetTimer(t->h, 1, 200, NULL); }
	call(t, TDN_DIALOG_CONSTRUCTED, 0, 0);
	call(t, TDN_CREATED, 0, 0);
}
static INT_PTR CALLBACK proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	struct ask *t = m == WM_INITDIALOG ? (struct ask *)lp : (struct ask *)GetPropW(h, key);
	INT_PTR r = TRUE;
	if (!t) return FALSE;
	#define ANSWER(v) do { SetWindowLongPtrW(h, DWLP_MSGRESULT, (LONG_PTR)(v)); return TRUE; } while (0)
	switch (m) {
	case WM_INITDIALOG: t->h = h; SetPropW(h, key, t); begin(t); return FALSE;
	case WM_ERASEBKGND: {
		RECT c;
		GetClientRect(h, &c);
		fill((HDC)wp, &c, SYS(BTNFACE));
		c.bottom = t->footy;
		fill((HDC)wp, &c, SYS(WINDOW));
		hline((HDC)wp, 0, c.right, t->footy, RGB(223, 223, 223));
		if (t->icon) DrawIconEx((HDC)wp, scale(11), scale(11), t->icon, scale(32), scale(32), 0, NULL, DI_NORMAL);
		if (t->ficon && t->foot) { RECT f; GetWindowRect(t->foot, &f); MapWindowPoints(NULL, h, (POINT *)&f, 2); DrawIconEx((HDC)wp, scale(11), f.top, t->ficon, scale(16), scale(16), 0, NULL, DI_NORMAL); }
		ANSWER(1);
	}
	case WM_CTLCOLORSTATIC: case WM_CTLCOLORBTN: {
		RECT f;
		GetWindowRect((HWND)lp, &f);
		MapWindowPoints(NULL, h, (POINT *)&f, 2);
		int white = f.top < t->footy;
		SetBkMode((HDC)wp, TRANSPARENT);
		SetTextColor((HDC)wp, (HWND)lp == t->main ? RGB(0, 51, 153) : SYS(WINDOWTEXT));
		return (INT_PTR)GetSysColorBrush(white ? COLOR_WINDOW : COLOR_BTNFACE);
	}
	case WM_COMMAND: {
		int id = LOWORD(wp);
		if (HIWORD(wp) != BN_CLICKED) return FALSE;
		if (id == ID_CHECK && lp) { t->checked = SendMessageW(t->check, BM_GETCHECK, 0, 0) == BST_CHECKED; call(t, TDN_VERIFICATION_CLICKED, (WPARAM)t->checked, 0); return TRUE; }
		if (id == ID_MORE && lp) { t->open = !t->open; AUTOFREE WCHAR *s = string(t->c->hInstance, t->open ? t->c->pszExpandedControlText : t->c->pszCollapsedControlText); SetWindowTextW(t->more, s ? s : t->open ? L"Hide details" : L"See details"); layout(t, FALSE); call(t, TDN_EXPANDO_BUTTON_CLICKED, (WPARAM)t->open, 0); return TRUE; }
		for (int i = 0; lp && i < t->nrad; i++) if ((HWND)lp == t->rad[i]) { t->radio = t->rid[i]; call(t, TDN_RADIO_BUTTON_CLICKED, (WPARAM)t->radio, 0); return TRUE; }
		for (int i = 0; i < t->nbtn; i++) if (lp ? (HWND)lp == t->btn[i] : (WORD)t->bid[i] == id) { press(t, t->bid[i]); return TRUE; }
		if (id == IDCANCEL && (t->c->dwFlags & TDF_ALLOW_DIALOG_CANCELLATION)) press(t, IDCANCEL);
		return TRUE;
	}
	case WM_SYSCOMMAND: if ((wp & 0xfff0) == SC_CLOSE) { if (by_id(t, IDCANCEL) || t->c->dwFlags & TDF_ALLOW_DIALOG_CANCELLATION || (t->nbtn == 1 && t->bid[0] == IDOK)) press(t, t->nbtn == 1 && t->bid[0] == IDOK && !(t->c->dwFlags & TDF_ALLOW_DIALOG_CANCELLATION) ? IDOK : IDCANCEL); return TRUE; } return FALSE;
	case WM_NOTIFY: { const NMHDR *n = (NMHDR *)lp; if (n->code == NM_CLICK || n->code == NM_RETURN) call(t, TDN_HYPERLINK_CLICKED, 0, (LPARAM)((NMLINK *)lp)->item.szUrl); return TRUE; }
	case WM_TIMER: if (wp == 1 && call(t, TDN_TIMER, GetTickCount() - t->start, 0) == S_FALSE) t->start = GetTickCount(); return TRUE;
	case WM_HELP: call(t, TDN_HELP, 0, 0); return TRUE;
	case WM_DESTROY: call(t, TDN_DESTROYED, 0, 0); RemovePropW(h, key); return TRUE;
	case TDM_CLICK_BUTTON: press(t, (int)wp); ANSWER(1);
	case TDM_CLICK_RADIO_BUTTON: for (int i = 0; i < t->nrad; i++) if (t->rid[i] == (int)wp) SendMessageW(t->rad[i], BM_CLICK, 0, 0); ANSWER(1);
	case TDM_CLICK_VERIFICATION: if (t->check) { SendMessageW(t->check, BM_SETCHECK, wp, 0); t->checked = wp != 0; if (lp) SetFocus(t->check); } ANSWER(1);
	case TDM_ENABLE_BUTTON: EnableWindow(by_id(t, (int)wp), lp != 0); ANSWER(1);
	case TDM_ENABLE_RADIO_BUTTON: for (int i = 0; i < t->nrad; i++) if (t->rid[i] == (int)wp) EnableWindow(t->rad[i], lp != 0); ANSWER(1);
	case TDM_SET_ELEMENT_TEXT: case TDM_UPDATE_ELEMENT_TEXT: {
		HWND e = wp == TDE_CONTENT ? t->text : wp == TDE_EXPANDED_INFORMATION ? t->extra : wp == TDE_FOOTER ? t->foot : wp == TDE_MAIN_INSTRUCTION ? t->main : NULL;
		AUTOFREE WCHAR *s = string(t->c->hInstance, (PCWSTR)lp);
		if (e) { SetWindowTextW(e, s ? s : L""); if (m == TDM_SET_ELEMENT_TEXT) layout(t, FALSE); else InvalidateRect(e, NULL, TRUE); }
		ANSWER(1);
	}
	case TDM_UPDATE_ICON: { HICON *i = wp == TDIE_ICON_MAIN ? &t->icon : &t->ficon, o = *i; *i = t->c->dwFlags & (wp == TDIE_ICON_MAIN ? TDF_USE_HICON_MAIN : TDF_USE_HICON_FOOTER) ? CopyIcon((HICON)lp) : picture(t->c->hInstance, (PCWSTR)lp, scale(wp == TDIE_ICON_MAIN ? 32 : 16)); if (o) DestroyIcon(o); layout(t, FALSE); ANSWER(1); }
	case TDM_SET_PROGRESS_BAR_POS: ANSWER(SendMessageW(t->bar, PBM_SETPOS, wp, 0));
	case TDM_SET_PROGRESS_BAR_RANGE: ANSWER(SendMessageW(t->bar, PBM_SETRANGE, 0, lp));
	case TDM_SET_PROGRESS_BAR_STATE: ANSWER(SendMessageW(t->bar, PBM_SETSTATE, wp, 0));
	case TDM_SET_PROGRESS_BAR_MARQUEE: ANSWER(SendMessageW(t->bar, PBM_SETMARQUEE, wp, lp));
	case TDM_SET_MARQUEE_PROGRESS_BAR: SetWindowLongPtrW(t->bar, GWL_STYLE, (LONG_PTR)(wp ? style_of(t->bar) | PBS_MARQUEE : style_of(t->bar) & ~(DWORD)PBS_MARQUEE)); ANSWER(1);
	case TDM_SET_BUTTON_ELEVATION_REQUIRED_STATE: ANSWER(1);
	case TDM_NAVIGATE_PAGE: {
		/* another page in the same frame */
		for (HWND k; (k = GetWindow(h, GW_CHILD)); ) DestroyWindow(k);
		DeleteObject(t->font); DeleteObject(t->big);
		if (t->icon) DestroyIcon(t->icon);
		if (t->ficon) DestroyIcon(t->ficon);
		KillTimer(h, 1);
		*t = (struct ask){ .c = (TASKDIALOGCONFIG *)lp, .h = h };
		begin(t);
		call(t, TDN_NAVIGATED, 0, 0);
		ANSWER(1);
	}
	default: r = FALSE;
	}
	return r;
}
EXPORT HRESULT WINAPI TaskDialogIndirect(const TASKDIALOGCONFIG *c, int *button, int *radio, BOOL *checked)
{
	if (!c || c->cbSize != sizeof *c) return E_INVALIDARG;
	InitCommonControls();
	struct { DLGTEMPLATE t; WORD menu, cls, title; } d = { .t = { .style = WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME | (c->dwFlags & TDF_CAN_BE_MINIMIZED ? WS_MINIMIZEBOX : 0), .dwExtendedStyle = c->dwFlags & TDF_RTL_LAYOUT ? WS_EX_LAYOUTRTL : 0, .cx = 100, .cy = 50 } };
	struct ask t = { .c = c };
	INT_PTR r = DialogBoxIndirectParamW(self, &d.t, c->hwndParent, proc, (LPARAM)&t);
	if (t.font) DeleteObject(t.font);
	if (t.big) DeleteObject(t.big);
	if (t.icon) DestroyIcon(t.icon);
	if (t.ficon) DestroyIcon(t.ficon);
	if (r == -1) return HRESULT_FROM_WIN32(GetLastError());
	if (button) *button = t.button;
	if (radio) *radio = t.radio;
	if (checked) *checked = t.checked;
	return S_OK;
}
EXPORT HRESULT WINAPI TaskDialog(HWND owner, HINSTANCE inst, PCWSTR title, PCWSTR main, PCWSTR text, TASKDIALOG_COMMON_BUTTON_FLAGS b, PCWSTR icon, int *button)
{
	TASKDIALOGCONFIG c = { .cbSize = sizeof c, .hwndParent = owner, .hInstance = inst, .dwCommonButtons = b, .pszWindowTitle = title, .pszMainInstruction = main, .pszContent = text };
	c.pszMainIcon = icon;
	return TaskDialogIndirect(&c, button, NULL, NULL);
}
