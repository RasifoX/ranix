/* SPDX-License-Identifier: EUPL-1.2 */
/* color.c: ChooseColor and ChooseFont */
#include "dlg.h"

/* ---- colours -------------------------------------------------------------------------------------------------------------------------- */

struct pick { CHOOSECOLORW *c; COLORREF now, own[16]; int slot; double h, s, v; HBITMAP field; BOOL quiet; };
static const WCHAR key[] = L"Ranix.Choose";
enum { ID_BASIC = 100, ID_OWN, ID_FIELD, ID_BAR, ID_SHOW, ID_R, ID_G, ID_B, ID_HEX, ID_ADD };
static const COLORREF basic[48] = {
	0x8080ff, 0x80ffff, 0x80ff80, 0x80ff00, 0xffff80, 0xff8000, 0xc080ff, 0xff80ff, 0x0000ff, 0x00ffff, 0x00ff80, 0x40ff00, 0xffff00, 0xc08000, 0xc08080, 0xff00ff,
	0x404080, 0x4080ff, 0x00ff00, 0x808000, 0x804000, 0xff8080, 0x400080, 0x8000ff, 0x000080, 0x0080ff, 0x008000, 0x408000, 0xff0000, 0xa00000, 0x800080, 0xff0080,
	0x000040, 0x004080, 0x004000, 0x404000, 0x800000, 0x400000, 0x400040, 0x800040, 0x000000, 0x008080, 0x408080, 0x808080, 0x808040, 0xc0c0c0, 0x400040, 0xffffff,
};
static COLORREF from_hsv(double h, double s, double v)
{
	int i = (int)(h / 60) % 6;
	double f = h / 60 - (int)(h / 60), p = v * (1 - s), q = v * (1 - f * s), t = v * (1 - (1 - f) * s), r, g, b;
	switch (i) { case 0: r = v; g = t; b = p; break; case 1: r = q; g = v; b = p; break; case 2: r = p; g = v; b = t; break; case 3: r = p; g = q; b = v; break; case 4: r = t; g = p; b = v; break; default: r = v; g = p; b = q; }
	return RGB((int)(r * 255 + .5), (int)(g * 255 + .5), (int)(b * 255 + .5));
}
static void to_hsv(struct pick *p)
{
	double r = GetRValue(p->now) / 255., g = GetGValue(p->now) / 255., b = GetBValue(p->now) / 255., hi = r > g ? r > b ? r : b : g > b ? g : b, lo = r < g ? r < b ? r : b : g < b ? g : b, d = hi - lo;
	p->v = hi;
	p->s = hi > 0 ? d / hi : 0;
	if (d > 0) { double h = r == hi ? (g - b) / d : g == hi ? 2 + (b - r) / d : 4 + (r - g) / d; p->h = h < 0 ? h * 60 + 360 : h * 60; }
}
static void tell(HWND h, struct pick *p, HWND but)
{
	WCHAR b[16];
	const int v[3] = { GetRValue(p->now), GetGValue(p->now), GetBValue(p->now) };
	p->quiet = TRUE;
	for (int i = 0; i < 3; i++) if (GetDlgItem(h, ID_R + i) != but) SetDlgItemInt(h, ID_R + i, (UINT)v[i], FALSE);
	wsprintfW(b, L"%02X%02X%02X", v[0], v[1], v[2]);
	if (GetDlgItem(h, ID_HEX) != but) SetDlgItemTextW(h, ID_HEX, b);
	p->quiet = FALSE;
	for (int i = ID_BASIC; i <= ID_SHOW; i++) InvalidateRect(GetDlgItem(h, i), NULL, FALSE);
}
static void block(HDC dc, int x, int y, int w, int h, COLORREF c) { RECT r = { x, y, x + w, y + h }; SetBkColor(dc, c); ExtTextOutW(dc, 0, 0, ETO_OPAQUE, &r, NULL, 0, NULL); }
static void grid(HDC dc, const RECT *r, const COLORREF *c, int n, COLORREF now, int slot)
{
	int cw = r->right / 8, ch = r->bottom / (n / 8);
	for (int i = 0; i < n; i++) {
		int x = i % 8 * cw, y = i / 8 * ch;
		if (slot >= 0 ? i == slot : c[i] == now) block(dc, x + 1, y + 1, cw - 2, ch - 2, 0);
		block(dc, x + 3, y + 3, cw - 6, ch - 6, RGB(130, 130, 130));
		block(dc, x + 4, y + 4, cw - 8, ch - 8, c[i]);
	}
}
static void draw(struct pick *p, const DRAWITEMSTRUCT *d)
{
	RECT r = d->rcItem;
	HDC dc = d->hDC;
	if (d->CtlID == ID_SHOW) { block(dc, 0, 0, r.right, r.bottom, RGB(130, 130, 130)); block(dc, 1, 1, r.right - 2, r.bottom - 2, p->now); return; }
	if (d->CtlID == ID_BASIC || d->CtlID == ID_OWN) { block(dc, 0, 0, r.right, r.bottom, GetSysColor(COLOR_BTNFACE)); grid(dc, &r, d->CtlID == ID_BASIC ? basic : p->own, d->CtlID == ID_BASIC ? 48 : 16, p->now, d->CtlID == ID_BASIC ? -1 : p->slot); return; }
	int w = r.right, h = r.bottom;
	BITMAPINFO bi = { .bmiHeader = { .biSize = sizeof bi.bmiHeader, .biWidth = w, .biHeight = -h, .biPlanes = 1, .biBitCount = 32 } };
	AUTOFREE DWORD *px_ = mem_get((SIZE_T)w * (SIZE_T)h * 4);
	if (!px_) return;
	for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) { COLORREF c = d->CtlID == ID_BAR ? from_hsv(359.9 * y / h, 1, 1) : from_hsv(p->h, (double)x / (w - 1), 1 - (double)y / (h - 1)); px_[y * w + x] = (DWORD)(GetRValue(c) << 16 | GetGValue(c) << 8 | GetBValue(c)); }
	SetDIBitsToDevice(dc, 0, 0, (DWORD)w, (DWORD)h, 0, 0, 0, (UINT)h, px_, &bi, DIB_RGB_COLORS);
	if (d->CtlID == ID_BAR) { int y = (int)(p->h * h / 360); block(dc, 0, y - 1, w, 3, 0xffffff); block(dc, 0, y, w, 1, 0); }
	else { int x = (int)(p->s * (w - 1)), y = (int)((1 - p->v) * (h - 1)); HGDIOBJ o = SelectObject(dc, GetStockObject(NULL_BRUSH)), q = SelectObject(dc, GetStockObject(p->v > .5 && p->s < .6 ? BLACK_PEN : WHITE_PEN)); Ellipse(dc, x - 5, y - 5, x + 6, y + 6); SelectObject(dc, o); SelectObject(dc, q); }
}
static LRESULT CALLBACK press(HWND h, UINT m, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref)
{
	struct pick *p = (struct pick *)ref;
	if (m == WM_LBUTTONDOWN || (m == WM_MOUSEMOVE && GetCapture() == h)) {
		RECT r;
		int x = (short)LOWORD(lp), y = (short)HIWORD(lp);
		GetClientRect(h, &r);
		if (id == ID_BASIC || id == ID_OWN) { int n = id == ID_BASIC ? 48 : 16, i = min(max(y, 0) * (n / 8) / (int)r.bottom, n / 8 - 1) * 8 + min(max(x, 0) * 8 / (int)r.right, 7); p->now = id == ID_BASIC ? basic[i] : p->own[i]; if (id == ID_OWN) p->slot = i; to_hsv(p); }
		else { if (m == WM_LBUTTONDOWN) SetCapture(h); x = min(max(x, 0), (int)r.right - 1); y = min(max(y, 0), (int)r.bottom - 1); if (id == ID_BAR) p->h = 359.9 * y / r.bottom; else { p->s = (double)x / (r.right - 1); p->v = 1 - (double)y / (r.bottom - 1); } p->now = from_hsv(p->h, p->s, p->v); }
		tell(GetParent(h), p, NULL);
		return 0;
	}
	if (m == WM_LBUTTONUP) { if (GetCapture() == h) ReleaseCapture(); return 0; }
	if (m == WM_LBUTTONDBLCLK && (id == ID_BASIC || id == ID_OWN)) { PostMessageW(GetParent(h), WM_COMMAND, IDOK, 0); return 0; }
	if (m == WM_NCHITTEST) return HTCLIENT;
	return DefSubclassProc(h, m, wp, lp);
}
static INT_PTR CALLBACK colors(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	struct pick *p = m == WM_INITDIALOG ? (struct pick *)lp : (struct pick *)GetPropW(h, key);
	if (!p) return FALSE;
	switch (m) {
	case WM_INITDIALOG: {
		SetPropW(h, key, p);
		SetWindowTextW(h, L"Color");
		int x = px(236), b = px(23);
		add(h, L"Static", L"Basic colors:", 0, -1, px(10), px(8), px(200), px(16));
		add(h, L"Static", NULL, SS_OWNERDRAW | SS_NOTIFY, ID_BASIC, px(8), px(26), px(216), px(144));
		add(h, L"Static", L"Custom colors:", 0, -1, px(10), px(178), px(200), px(16));
		add(h, L"Static", NULL, SS_OWNERDRAW | SS_NOTIFY, ID_OWN, px(8), px(196), px(216), px(48));
		add(h, L"Static", NULL, SS_OWNERDRAW | SS_NOTIFY, ID_FIELD, x, px(10), px(196), px(180));
		add(h, L"Static", NULL, SS_OWNERDRAW | SS_NOTIFY, ID_BAR, x + px(206), px(10), px(18), px(180));
		add(h, L"Static", NULL, SS_OWNERDRAW, ID_SHOW, x, px(200), px(60), px(44));
		static const WCHAR *const n[] = { L"&Red:", L"&Green:", L"Bl&ue:", L"&Hex:" };
		for (int i = 0; i < 4; i++) { int cx = x + px(70) + i % 2 * px(84), cy = px(198) + i / 2 * px(25); add(h, L"Static", n[i], 0, -1, cx, cy + px(4), px(42), px(16)); add(h, L"Edit", NULL, WS_TABSTOP | (i < 3 ? ES_NUMBER : ES_UPPERCASE), ID_R + i, cx + px(44), cy, i < 3 ? px(34) : px(34) + 0, px(21)); SendDlgItemMessageW(h, ID_R + i, EM_LIMITTEXT, i < 3 ? 3 : 6, 0); }
		SetWindowPos(GetDlgItem(h, ID_HEX), NULL, 0, 0, px(60), px(21), SWP_NOMOVE | SWP_NOZORDER);
		add(h, L"Button", L"OK", WS_TABSTOP | BS_DEFPUSHBUTTON, IDOK, px(10), px(256), px(75), b);
		add(h, L"Button", L"Cancel", WS_TABSTOP, IDCANCEL, px(92), px(256), px(75), b);
		add(h, L"Button", L"&Add to Custom Colors", WS_TABSTOP, ID_ADD, x, px(256), px(224), b);
		for (int i = ID_BASIC; i <= ID_BAR; i++) SetWindowSubclass(GetDlgItem(h, i), press, (UINT_PTR)i, (DWORD_PTR)p);
		center(h, px(488), px(290));
		to_hsv(p);
		tell(h, p, NULL);
		SetFocus(GetDlgItem(h, IDOK));
		return FALSE;
	}
	case WM_DRAWITEM: draw(p, (DRAWITEMSTRUCT *)lp); return TRUE;
	case WM_COMMAND: {
		int id = LOWORD(wp);
		if (id == IDOK || id == IDCANCEL) { EndDialog(h, id); return TRUE; }
		if (id == ID_ADD) { p->own[p->slot] = p->now; p->slot = (p->slot + 1) % 16; tell(h, p, NULL); return TRUE; }
		if (HIWORD(wp) == EN_CHANGE && !p->quiet) {
			if (id == ID_HEX) { WCHAR b[16]; int n = GetDlgItemTextW(h, id, b, COUNT(b)); DWORD v = 0; for (int i = 0; i < n; i++) { int c = b[i] >= '0' && b[i] <= '9' ? b[i] - '0' : (b[i] | 32) >= 'a' && (b[i] | 32) <= 'f' ? (b[i] | 32) - 'a' + 10 : -1; if (c < 0) return TRUE; v = v * 16 + (DWORD)c; } if (n != 6) return TRUE; p->now = RGB(v >> 16 & 255, v >> 8 & 255, v & 255); }
			else p->now = RGB(min(GetDlgItemInt(h, ID_R, NULL, FALSE), 255), min(GetDlgItemInt(h, ID_G, NULL, FALSE), 255), min(GetDlgItemInt(h, ID_B, NULL, FALSE), 255));
			to_hsv(p);
			tell(h, p, (HWND)lp);
		}
		return TRUE;
	}
	}
	return FALSE;
}
EXPORT BOOL WINAPI ChooseColorW(LPCHOOSECOLORW c)
{
	if (!c || c->lStructSize != sizeof *c) { last_error = CDERR_STRUCTSIZE; return FALSE; }
	struct pick p = { .c = c, .now = c->Flags & CC_RGBINIT ? c->rgbResult & 0xffffff : 0 };
	last_error = 0;
	for (int i = 0; i < 16; i++) p.own[i] = c->lpCustColors ? c->lpCustColors[i] & 0xffffff : 0xffffff;
	INT_PTR r = run_dialog(c->hwndOwner, colors, &p, 0);
	if (r == -1) last_error = CDERR_DIALOGFAILURE;
	/* the custom ones are kept also when it was given up */
	if (c->lpCustColors) memcpy(c->lpCustColors, p.own, sizeof p.own);
	if (r != IDOK) return FALSE;
	c->rgbResult = p.now;
	return TRUE;
}
EXPORT BOOL WINAPI ChooseColorA(LPCHOOSECOLORA c) { return ChooseColorW((LPCHOOSECOLORW)c); }

/* ---- fonts ------------------------------------------------------------------------------------------------------------------------------------ */

enum { ID_SIZES = cmb3, ID_FACES = cmb1, ID_STYLES = cmb2, ID_STRIKE = chx1, ID_UNDER = chx2, ID_SAMPLE = stc5, ID_COLOR = cmb4 };
struct fonts { CHOOSEFONTW *c; LOGFONTW now; int points; HFONT f; BOOL live; WCHAR face[LF_FACESIZE]; COLORREF color; HWND h; };
static const struct { const WCHAR *n; COLORREF c; } named[] = { { L"Black", 0 }, { L"Maroon", 0x80 }, { L"Green", 0x8000 }, { L"Olive", 0x8080 }, { L"Navy", 0x800000 }, { L"Purple", 0x800080 }, { L"Teal", 0x808000 }, { L"Gray", 0x808080 }, { L"Silver", 0xc0c0c0 }, { L"Red", 0xff }, { L"Lime", 0xff00 }, { L"Yellow", 0xffff }, { L"Blue", 0xff0000 }, { L"Fuchsia", 0xff00ff }, { L"Aqua", 0xffff00 }, { L"White", 0xffffff } };
static int CALLBACK face(const LOGFONTW *l, const TEXTMETRICW *t, DWORD type, LPARAM lp)
{
	struct fonts *p = (struct fonts *)lp;
	HWND b = GetDlgItem(p->h, ID_FACES);
	UNUSED(t);
	if (l->lfFaceName[0] == '@') return 1;
	if (p->c->Flags & CF_FIXEDPITCHONLY && (l->lfPitchAndFamily & 3) != FIXED_PITCH) return 1;
	if (p->c->Flags & CF_TTONLY && !(type & TRUETYPE_FONTTYPE)) return 1;
	if (p->c->Flags & CF_SCRIPTSONLY && l->lfCharSet == SYMBOL_CHARSET) return 1;
	if (SendMessageW(b, CB_FINDSTRINGEXACT, (WPARAM)-1, (LPARAM)l->lfFaceName) == CB_ERR) SendMessageW(b, CB_ADDSTRING, 0, (LPARAM)l->lfFaceName);
	return 1;
}
static int CALLBACK style(const LOGFONTW *l, const TEXTMETRICW *t, DWORD type, LPARAM lp)
{
	HWND b = GetDlgItem(((struct fonts *)lp)->h, ID_STYLES);
	const WCHAR *n = l->lfWeight >= 600 ? l->lfItalic ? L"Bold Italic" : L"Bold" : l->lfItalic ? L"Italic" : L"Regular";
	UNUSED(t); UNUSED(type);
	if (SendMessageW(b, CB_FINDSTRINGEXACT, (WPARAM)-1, (LPARAM)n) == CB_ERR) { LRESULT i = SendMessageW(b, CB_ADDSTRING, 0, (LPARAM)n); SendMessageW(b, CB_SETITEMDATA, (WPARAM)i, (l->lfWeight >= 600) | (l->lfItalic ? 2 : 0)); }
	return 1;
}
static void styles(struct fonts *p)
{
	HWND b = GetDlgItem(p->h, ID_STYLES);
	LOGFONTW l = { .lfCharSet = DEFAULT_CHARSET };
	HDC dc = GetDC(NULL);
	SendMessageW(b, CB_RESETCONTENT, 0, 0);
	wcs_copy(l.lfFaceName, p->now.lfFaceName, LF_FACESIZE);
	EnumFontFamiliesExW(dc, &l, style, (LPARAM)p, 0);
	ReleaseDC(NULL, dc);
	/* what a font does not have is made from what it has */
	static const WCHAR *const all[4] = { L"Regular", L"Bold", L"Italic", L"Bold Italic" };
	for (int i = 0; i < 4; i++) if (SendMessageW(b, CB_FINDSTRINGEXACT, (WPARAM)-1, (LPARAM)all[i]) == CB_ERR) { LRESULT k = SendMessageW(b, CB_ADDSTRING, 0, (LPARAM)all[i]); SendMessageW(b, CB_SETITEMDATA, (WPARAM)k, i); }
	const WCHAR *w = all[(p->now.lfWeight >= 600) + (p->now.lfItalic ? 2 : 0)];
	LRESULT i = SendMessageW(b, CB_FINDSTRINGEXACT, (WPARAM)-1, (LPARAM)w);
	SendMessageW(b, CB_SETCURSEL, (WPARAM)i, 0);
	SetWindowTextW(b, w);
}
static void sample(struct fonts *p)
{
	HWND s = GetDlgItem(p->h, ID_SAMPLE);
	HDC dc = GetDC(p->h);
	p->now.lfHeight = -MulDiv(p->points, GetDeviceCaps(dc, LOGPIXELSY), 720);
	p->now.lfWidth = 0;
	ReleaseDC(p->h, dc);
	HFONT o = p->f;
	p->f = CreateFontIndirectW(&p->now);
	SendMessageW(s, WM_SETFONT, (WPARAM)p->f, TRUE);
	if (o) DeleteObject(o);
}
static void read(struct fonts *p, int id, BOOL list)
{
	WCHAR b[64];
	HWND c = GetDlgItem(p->h, id);
	LRESULT i = SendMessageW(c, CB_GETCURSEL, 0, 0);
	*b = 0;
	if (list && i >= 0) SendMessageW(c, CB_GETLBTEXT, (WPARAM)i, (LPARAM)b); else GetWindowTextW(c, b, COUNT(b));
	if (id == ID_FACES) { if (SendMessageW(c, CB_FINDSTRINGEXACT, (WPARAM)-1, (LPARAM)b) == CB_ERR) return; wcs_copy(p->now.lfFaceName, b, LF_FACESIZE); styles(p); }
	else if (id == ID_STYLES) { i = SendMessageW(c, CB_FINDSTRINGEXACT, (WPARAM)-1, (LPARAM)b); if (i < 0) return; LRESULT v = SendMessageW(c, CB_GETITEMDATA, (WPARAM)i, 0); p->now.lfWeight = v & 1 ? FW_BOLD : FW_NORMAL; p->now.lfItalic = (v & 2) != 0; }
	else if (id == ID_SIZES) { int n = 0; for (const WCHAR *s = b; *s >= '0' && *s <= '9'; s++) n = min(n * 10 + *s - '0', 2000); if (n < 1) return; p->points = n * 10; }
	else if (id == ID_COLOR && i >= 0) { p->color = named[i].c; InvalidateRect(GetDlgItem(p->h, ID_SAMPLE), NULL, TRUE); }
	sample(p);
}
static INT_PTR CALLBACK choose(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	struct fonts *p = m == WM_INITDIALOG ? (struct fonts *)lp : (struct fonts *)GetPropW(h, key);
	if (!p) return FALSE;
	CHOOSEFONTW *c = p->c;
	switch (m) {
	case WM_INITDIALOG: {
		static const BYTE size[] = { 8, 9, 10, 11, 12, 14, 16, 18, 20, 22, 24, 26, 28, 36, 48, 72 };
		SetPropW(h, key, p);
		p->h = h;
		SetWindowTextW(h, L"Font");
		add(h, L"Static", L"&Font:", 0, stc1, px(10), px(8), px(100), px(16));
		add(h, L"ComboBox", NULL, WS_TABSTOP | WS_VSCROLL | CBS_SIMPLE | CBS_SORT | CBS_AUTOHSCROLL, ID_FACES, px(10), px(26), px(170), px(150));
		add(h, L"Static", L"Font st&yle:", 0, stc2, px(190), px(8), px(100), px(16));
		add(h, L"ComboBox", NULL, WS_TABSTOP | WS_VSCROLL | CBS_SIMPLE, ID_STYLES, px(190), px(26), px(110), px(150));
		add(h, L"Static", L"&Size:", 0, stc3, px(310), px(8), px(60), px(16));
		add(h, L"ComboBox", NULL, WS_TABSTOP | WS_VSCROLL | CBS_SIMPLE, ID_SIZES, px(310), px(26), px(60), px(150));
		if (c->Flags & CF_EFFECTS) {
			add(h, L"Button", L"Effects", BS_GROUPBOX, grp1, px(10), px(184), px(170), px(108));
			add(h, L"Button", L"Stri&keout", WS_TABSTOP | BS_AUTOCHECKBOX, ID_STRIKE, px(20), px(204), px(140), px(18));
			add(h, L"Button", L"&Underline", WS_TABSTOP | BS_AUTOCHECKBOX, ID_UNDER, px(20), px(224), px(140), px(18));
			add(h, L"Static", L"&Color:", 0, stc4, px(20), px(246), px(140), px(16));
			add(h, L"ComboBox", NULL, WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST, ID_COLOR, px(20), px(262), px(150), px(200));
			for (int i = 0; i < COUNT(named); i++) { SendDlgItemMessageW(h, ID_COLOR, CB_ADDSTRING, 0, (LPARAM)named[i].n); if (named[i].c == p->color) SendDlgItemMessageW(h, ID_COLOR, CB_SETCURSEL, (WPARAM)i, 0); }
			CheckDlgButton(h, ID_STRIKE, p->now.lfStrikeOut != 0);
			CheckDlgButton(h, ID_UNDER, p->now.lfUnderline != 0);
		}
		add(h, L"Button", L"Sample", BS_GROUPBOX, grp2, px(190), px(184), px(260), px(108));
		add(h, L"Static", L"AaBbYyZz", SS_CENTER | SS_CENTERIMAGE, ID_SAMPLE, px(200), px(204), px(240), px(80));
		add(h, L"Button", L"OK", WS_TABSTOP | BS_DEFPUSHBUTTON, IDOK, px(380), px(26), px(72), px(23));
		add(h, L"Button", L"Cancel", WS_TABSTOP, IDCANCEL, px(380), px(54), px(72), px(23));
		if (c->Flags & CF_APPLY) add(h, L"Button", L"&Apply", WS_TABSTOP, psh3, px(380), px(82), px(72), px(23));
		LOGFONTW l = { .lfCharSet = DEFAULT_CHARSET };
		HDC dc = GetDC(NULL);
		EnumFontFamiliesExW(dc, &l, face, (LPARAM)p, 0);
		ReleaseDC(NULL, dc);
		WCHAR b[16];
		int at = -1;
		for (int i = 0; i < COUNT(size); i++) { if (c->Flags & CF_LIMITSIZE && (size[i] < c->nSizeMin || size[i] > c->nSizeMax)) continue; wsprintfW(b, L"%d", size[i]); LRESULT k = SendDlgItemMessageW(h, ID_SIZES, CB_ADDSTRING, 0, (LPARAM)b); if (size[i] * 10 == p->points) at = (int)k; }
		LRESULT i = SendDlgItemMessageW(h, ID_FACES, CB_FINDSTRINGEXACT, (WPARAM)-1, (LPARAM)p->now.lfFaceName);
		if (i < 0) { i = 0; SendDlgItemMessageW(h, ID_FACES, CB_GETLBTEXT, 0, (LPARAM)p->now.lfFaceName); }
		SendDlgItemMessageW(h, ID_FACES, CB_SETCURSEL, (WPARAM)i, 0);
		SetDlgItemTextW(h, ID_FACES, p->now.lfFaceName);
		wsprintfW(b, L"%d", (p->points + 5) / 10);
		SendDlgItemMessageW(h, ID_SIZES, CB_SETCURSEL, (WPARAM)at, 0);
		SetDlgItemTextW(h, ID_SIZES, b);
		styles(p);
		sample(p);
		center(h, px(462), px(302));
		p->live = TRUE;
		SetFocus(GetDlgItem(h, ID_FACES));
		return FALSE;
	}
	case WM_CTLCOLORSTATIC: if ((HWND)lp == GetDlgItem(h, ID_SAMPLE)) { SetTextColor((HDC)wp, p->color); SetBkMode((HDC)wp, TRANSPARENT); return (INT_PTR)GetSysColorBrush(COLOR_BTNFACE); } return FALSE;
	case WM_COMMAND: {
		int id = LOWORD(wp), n = HIWORD(wp);
		if (!p->live) return FALSE;
		if (id == IDOK) {
			WCHAR b[64];
			GetDlgItemTextW(h, ID_FACES, b, COUNT(b));
			if (c->Flags & CF_FORCEFONTEXIST && SendDlgItemMessageW(h, ID_FACES, CB_FINDSTRINGEXACT, (WPARAM)-1, (LPARAM)b) == CB_ERR) { MessageBoxW(h, L"There is no font with that name.\nChoose a font from the list of fonts.", L"Font", MB_OK | MB_ICONINFORMATION); return TRUE; }
			if (c->Flags & CF_LIMITSIZE && (p->points / 10 < c->nSizeMin || p->points / 10 > c->nSizeMax)) { wsprintfW(b, L"Size must be between %d and %d points.", c->nSizeMin, c->nSizeMax); MessageBoxW(h, b, L"Font", MB_OK | MB_ICONINFORMATION); return TRUE; }
			EndDialog(h, IDOK);
		} else if (id == IDCANCEL) EndDialog(h, IDCANCEL);
		else if (id == ID_FACES || id == ID_STYLES || id == ID_SIZES || id == ID_COLOR) { if (n == CBN_SELCHANGE) read(p, id, TRUE); else if (n == CBN_EDITCHANGE) read(p, id, FALSE); }
		else if (id == ID_STRIKE || id == ID_UNDER) { p->now.lfStrikeOut = IsDlgButtonChecked(h, ID_STRIKE) == BST_CHECKED; p->now.lfUnderline = IsDlgButtonChecked(h, ID_UNDER) == BST_CHECKED; sample(p); }
		return TRUE;
	}
	}
	return FALSE;
}
EXPORT BOOL WINAPI ChooseFontW(LPCHOOSEFONTW c)
{
	if (!c || c->lStructSize != sizeof *c) { last_error = CDERR_STRUCTSIZE; return FALSE; }
	last_error = 0;
	struct fonts p = { .c = c, .points = 100, .color = c->Flags & CF_EFFECTS ? c->rgbColors : 0 };
	HDC dc = GetDC(NULL);
	if (c->Flags & CF_INITTOLOGFONTSTRUCT && c->lpLogFont) { p.now = *c->lpLogFont; int k = p.now.lfHeight; if (k) p.points = MulDiv(k < 0 ? -k : k * 5 / 6, 720, GetDeviceCaps(dc, LOGPIXELSY)); p.points = (p.points + 5) / 10 * 10; }
	else p.now = (LOGFONTW){ .lfWeight = FW_NORMAL, .lfCharSet = DEFAULT_CHARSET, .lfFaceName = L"Segoe UI" };
	ReleaseDC(NULL, dc);
	INT_PTR r = run_dialog(c->hwndOwner, choose, &p, 0);
	if (p.f) DeleteObject(p.f);
	if (r != IDOK) { if (r == -1) last_error = CDERR_DIALOGFAILURE; return FALSE; }
	if (c->lpLogFont) *c->lpLogFont = p.now;
	c->iPointSize = p.points;
	c->rgbColors = p.color;
	c->nFontType = (WORD)(SCREEN_FONTTYPE | (p.now.lfWeight >= 600 ? BOLD_FONTTYPE : p.now.lfItalic ? 0 : REGULAR_FONTTYPE) | (p.now.lfItalic ? ITALIC_FONTTYPE : 0));
	return TRUE;
}
EXPORT BOOL WINAPI ChooseFontA(LPCHOOSEFONTA c)
{
	LOGFONTW l = { 0 };
	CHOOSEFONTW w;
	if (!c || c->lStructSize != sizeof *c) { last_error = CDERR_STRUCTSIZE; return FALSE; }
	memcpy(&w, c, sizeof w);
	w.lpLogFont = &l;
	if (c->lpLogFont) { memcpy(&l, c->lpLogFont, offsetof(LOGFONTA, lfFaceName)); int k = 0; while (k < LF_FACESIZE - 1 && c->lpLogFont->lfFaceName[k]) k++; if (k) MultiByteToWideChar(CP_ACP, 0, c->lpLogFont->lfFaceName, k, l.lfFaceName, LF_FACESIZE - 1); }
	if (!ChooseFontW(&w)) return FALSE;
	if (c->lpLogFont) { memcpy(c->lpLogFont, &l, offsetof(LOGFONTA, lfFaceName)); ansi_fit(c->lpLogFont->lfFaceName, LF_FACESIZE, l.lfFaceName); }
	c->iPointSize = w.iPointSize; c->rgbColors = w.rgbColors; c->nFontType = w.nFontType;
	return TRUE;
}
