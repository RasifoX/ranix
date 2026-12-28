/* SPDX-License-Identifier: EUPL-1.2 */
/* comboex.c: a combo box with pictures: a frame around the one of user32, which asks us to draw */
#include "cc.h"

struct cbi { WCHAR *text; int image, sel, overlay, indent; LPARAM data; };
struct cbx { struct base b; HWND c, e; HIMAGELIST il; DWORD ex; struct cbi field; };
static struct cbi *at(const struct cbx *t, int i) { LRESULT r = SendMessageW(t->c, CB_GETITEMDATA, (WPARAM)i, 0); return i < 0 || r == CB_ERR ? NULL : (struct cbi *)r; }
static void put(struct cbi *k, const COMBOBOXEXITEMW *o, BOOL ansi)
{
	if (o->mask & CBEIF_TEXT) { text_free(k->text); k->text = text_in(o->pszText, ansi); }
	if (o->mask & CBEIF_IMAGE) k->image = o->iImage;
	if (o->mask & CBEIF_SELECTEDIMAGE) k->sel = o->iSelectedImage;
	if (o->mask & CBEIF_OVERLAY) k->overlay = o->iOverlay;
	if (o->mask & CBEIF_INDENT) k->indent = o->iIndent;
	if (o->mask & CBEIF_LPARAM) k->data = o->lParam;
}
static const WCHAR *words(struct cbx *t, int i, struct cbi *k, NMCOMBOBOXEXW *n)
{
	static const WCHAR none[] = L"";
	if (!IS_CB(k->text)) return k->text ? k->text : none;
	static WCHAR b[512];
	*b = 0;
	*n = (NMCOMBOBOXEXW){ .ceItem = { .mask = CBEIF_TEXT, .iItem = i, .pszText = b, .cchTextMax = COUNT(b), .lParam = k->data } };
	notify(&t->b, CBEN_GETDISPINFOW, n);
	return n->ceItem.pszText ? n->ceItem.pszText : none;
}
static void draw(struct cbx *t, const DRAWITEMSTRUCT *d)
{
	struct cbi *k = d->itemID == (UINT)-1 ? NULL : (struct cbi *)d->itemData;
	BOOL sel = d->itemState & ODS_SELECTED;
	RECT r = d->rcItem;
	NMCOMBOBOXEXW n;
	fill(d->hDC, &r, sel ? SYS(HIGHLIGHT) : SYS(WINDOW));
	if (!k) return;
	SIZE z = il_size(t->il);
	int x = r.left + scale(3) + k->indent * scale(10), g = sel ? k->sel : k->image;
	if (z.cx && !(t->ex & CBES_EX_NOEDITIMAGE)) { if (g >= 0) il_draw(t->il, g, d->hDC, x, (r.top + r.bottom - z.cy) / 2, ILD_TRANSPARENT, FALSE); x += z.cx + scale(4); }
	RECT q = { x, r.top, r.right, r.bottom };
	SetTextColor(d->hDC, d->itemState & ODS_DISABLED ? SYS(GRAYTEXT) : sel ? SYS(HIGHLIGHTTEXT) : SYS(WINDOWTEXT));
	SetBkMode(d->hDC, TRANSPARENT);
	DrawTextW(d->hDC, words(t, (int)d->itemID, k, &n), -1, &q, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
}
/* as tall as the field, plus the frame it may have; the width stays */
static void fit(struct cbx *t, HWND h)
{
	RECT r, o, i;
	GetWindowRect(t->c, &r); GetWindowRect(h, &o); GetClientRect(h, &i);
	int want = rc_h(&r) + rc_h(&o) - rc_h(&i);
	if (rc_h(&o) != want) SetWindowPos(h, NULL, 0, 0, rc_w(&o), want, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}
static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	struct cbx *t = state_of(h);
	if (!t && m != WM_NCCREATE) return DefWindowProcW(h, m, wp, lp);
	switch (m) {
	case WM_NCCREATE: if (!(t = base_new(h, sizeof *t))) return FALSE; break;
	case WM_CREATE: {
		RECT r;
		GetClientRect(h, &r);
		t->c = CreateWindowExW(0, L"ComboBox", NULL, (style_of(h) & (0xffff & ~(DWORD)(CBS_SORT | CBS_HASSTRINGS | CBS_OWNERDRAWVARIABLE))) | CBS_OWNERDRAWFIXED | CBS_NOINTEGRALHEIGHT | WS_CHILD | WS_VISIBLE | WS_VSCROLL, 0, 0, r.right, max((int)r.bottom, scale(200)), h, (HMENU)GetWindowLongPtrW(h, GWLP_ID), self, NULL);
		SendMessageW(t->c, WM_SETFONT, (WPARAM)font_of(&t->b), 0);
		t->e = (style_of(h) & 3) == CBS_DROPDOWNLIST ? NULL : GetWindow(t->c, GW_CHILD);
		fit(t, h);
		return 0;
	}
	case WM_NCDESTROY: base_free(t); return 0;
	case WM_SIZE: SetWindowPos(t->c, NULL, 0, 0, LOWORD(lp), scale(200), SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE); fit(t, h); return 0;
	case WM_SETFONT: t->b.font = (HFONT)wp; SendMessageW(t->c, m, wp, lp); return 0;
	case WM_SETFOCUS: SetFocus(t->c); return 0;
	case WM_ENABLE: EnableWindow(t->c, wp != 0); return 0;
	case WM_DRAWITEM: draw(t, (DRAWITEMSTRUCT *)lp); return TRUE;
	case WM_MEASUREITEM: { MEASUREITEMSTRUCT *q = (MEASUREITEMSTRUCT *)lp; q->itemHeight = (UINT)max(font_height(font_of(&t->b)) + scale(2), (int)il_size(t->il).cy + scale(1)); return TRUE; }
	case WM_DELETEITEM: { struct cbi *k = (struct cbi *)((DELETEITEMSTRUCT *)lp)->itemData; if (k) { text_free(k->text); mem_put(k); } return TRUE; }
	case WM_COMMAND: if ((HWND)lp == t->c) { if (HIWORD(wp) == CBN_SELCHANGE && t->e) { struct cbi *k = at(t, (int)SendMessageW(t->c, CB_GETCURSEL, 0, 0)); NMCOMBOBOXEXW n; if (k) SetWindowTextW(t->e, words(t, 0, k, &n)); } return SendMessageW(GetParent(h), WM_COMMAND, MAKEWPARAM(GetWindowLongPtrW(h, GWLP_ID), HIWORD(wp)), (LPARAM)h); } return 0;
	case WM_SETTEXT: case WM_GETTEXT: case WM_GETTEXTLENGTH: if (t->e) return SendMessageW(t->e, m, wp, lp); { NMCOMBOBOXEXW n; struct cbi *k = at(t, (int)SendMessageW(t->c, CB_GETCURSEL, 0, 0)); const WCHAR *s = k ? words(t, 0, k, &n) : L""; return m == WM_SETTEXT ? FALSE : m == WM_GETTEXT ? text_out(s, (void *)lp, (int)wp, FALSE) : (LRESULT)wcslen(s); }
	case CBEM_INSERTITEMW: case CBEM_INSERTITEMA: {
		const COMBOBOXEXITEMW *o = (COMBOBOXEXITEMW *)lp;
		struct cbi *k = mem_get(sizeof *k);
		if (!k) return -1;
		k->image = k->sel = -1;
		put(k, o, m == CBEM_INSERTITEMA);
		if (o->mask & CBEIF_IMAGE && !(o->mask & CBEIF_SELECTEDIMAGE)) k->sel = k->image;
		LRESULT i = SendMessageW(t->c, CB_INSERTSTRING, (WPARAM)o->iItem, (LPARAM)k);
		if (i < 0) { text_free(k->text); mem_put(k); }
		return i;
	}
	case CBEM_SETITEMW: case CBEM_SETITEMA: { const COMBOBOXEXITEMW *o = (COMBOBOXEXITEMW *)lp; struct cbi *k = o->iItem == -1 ? &t->field : at(t, (int)o->iItem); if (!k) return FALSE; put(k, o, m == CBEM_SETITEMA); if (o->iItem == -1 && t->e && o->mask & CBEIF_TEXT) SetWindowTextW(t->e, txt(k->text)); InvalidateRect(t->c, NULL, FALSE); return TRUE; }
	case CBEM_GETITEMW: case CBEM_GETITEMA: { COMBOBOXEXITEMW *o = (COMBOBOXEXITEMW *)lp; NMCOMBOBOXEXW n; int i = o->iItem == -1 ? (int)SendMessageW(t->c, CB_GETCURSEL, 0, 0) : (int)o->iItem; struct cbi *k = at(t, i); if (!k) return FALSE; if (o->mask & CBEIF_TEXT) text_out(words(t, i, k, &n), o->pszText, o->cchTextMax, m == CBEM_GETITEMA); if (o->mask & CBEIF_IMAGE) o->iImage = k->image; if (o->mask & CBEIF_SELECTEDIMAGE) o->iSelectedImage = k->sel; if (o->mask & CBEIF_OVERLAY) o->iOverlay = k->overlay; if (o->mask & CBEIF_INDENT) o->iIndent = k->indent; if (o->mask & CBEIF_LPARAM) o->lParam = k->data; return TRUE; }
	case CBEM_DELETEITEM: return SendMessageW(t->c, CB_DELETESTRING, wp, 0);
	case CBEM_SETIMAGELIST: { HIMAGELIST o = t->il; t->il = (HIMAGELIST)lp; int k = max(font_height(font_of(&t->b)) + scale(2), (int)il_size(t->il).cy + scale(1)); SendMessageW(t->c, CB_SETITEMHEIGHT, 0, k); SendMessageW(t->c, CB_SETITEMHEIGHT, (WPARAM)-1, k); InvalidateRect(t->c, NULL, FALSE); return (LRESULT)o; }
	case CBEM_GETIMAGELIST: return (LRESULT)t->il;
	case CBEM_GETCOMBOCONTROL: return (LRESULT)t->c;
	case CBEM_GETEDITCONTROL: return (LRESULT)t->e;
	case CBEM_SETEXTENDEDSTYLE: { DWORD o = t->ex; t->ex = wp ? (o & ~(DWORD)wp) | ((DWORD)lp & (DWORD)wp) : (DWORD)lp; return o; }
	case CBEM_GETEXTENDEDSTYLE: return t->ex;
	case CBEM_HASEDITCHANGED: return FALSE;
	case CB_GETITEMDATA: { struct cbi *k = at(t, (int)wp); return k ? k->data : CB_ERR; }
	case CB_SETITEMDATA: { struct cbi *k = at(t, (int)wp); if (!k) return CB_ERR; k->data = lp; return 0; }
	case CB_FINDSTRINGEXACT: { NMCOMBOBOXEXW n; int c = (int)SendMessageW(t->c, CB_GETCOUNT, 0, 0); for (int i = 1; i <= c; i++) { int k = ((int)wp + i) % c; if (!_wcsicmp(words(t, k, at(t, k), &n), (WCHAR *)lp)) return k; } return CB_ERR; }
	}
	if (m >= CB_GETEDITSEL && m <= 0x0163) return SendMessageW(t->c, m, wp, lp);
	return base_proc(&t->b, h, m, wp, lp);
}
void comboex_init(void) { cc_class(WC_COMBOBOXEXW, proc, 0, 32512); }
