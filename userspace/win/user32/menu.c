/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * menu.c: menus as data (making, changing, asking), their drawing in the bar
 * of a window and as popup windows, and the loop in which the user chooses.
 */
#include "user.h"
#include "names.h"

#define MN_SETHMENU  0x01E0
#define MN_GETHMENU  0x01E1

struct item {
	UINT type, state, id;                   /* MFT_*, MFS_* */
	HMENU sub;
	WCHAR *text;
	HBITMAP bmp, on, off;                   /* picture of the line; marks for checked and not checked */
	ULONG_PTR data;
	/* where it was drawn last: in the client area of the popup, or in the window for a bar */
	RECT r;
	int tabx;                               /* where the part behind the tab begins */
};
struct menu {
	HMENU h;
	struct item *it;
	int n, room;
	BOOL popup, system;
	DWORD style;                            /* MNS_* */
	UINT maxh;
	HBRUSH back;
	DWORD help;
	ULONG_PTR data;
	HWND owner;                             /* a bar: window it is in; sysmenu: whose */
	HWND wnd;                               /* the popup window while it is open */
	int cx, cy;                             /* size as measured last; 0 = measure again */
	int focus;                              /* line that is chosen now, -1 = none */
};

/* ---- handles: bit 0 and bit 15 set, bit 16 clear, 1-14 place, 17-30 reuse. Never a number a child window could have ------------- */

static struct menu *table[16384];
static uint16_t reuse[16384];

static struct menu *menu_get(HMENU h)
{
	uint32_t v = (uint32_t)(ULONG_PTR)h;
	struct menu *m = (v & 0x18001) == 0x8001 ? table[v >> 1 & 0x3fff] : NULL;
	return m && (uint32_t)(ULONG_PTR)m->h == v ? m : NULL;
}
static struct menu *menu_want(HMENU h) { struct menu *m = menu_get(h); if (!m) SetLastError(ERROR_INVALID_MENU_HANDLE); return m; }

static HMENU menu_new(BOOL popup)
{
	static int next = 1;
	struct menu *m = mem_get(sizeof *m);
	if (!m) return NULL;
	user_lock();
	int i = next, n = 0;
	while (table[i]) { if (++i == 16384) i = 1; if (++n == 16384) { user_unlock(); mem_put(m); return NULL; } }
	next = i + 1 == 16384 ? 1 : i + 1;
	reuse[i] = (uint16_t)((reuse[i] + 1) & 0x3fff);
	if (!reuse[i]) reuse[i] = 1;
	m->h = (HMENU)(ULONG_PTR)(0x8001u | (uint32_t)i << 1 | (uint32_t)reuse[i] << 17);
	m->popup = popup;
	m->focus = -1;
	table[i] = m;
	user_unlock();
	return m->h;
}
EXPORT HMENU WINAPI CreateMenu(void) { return menu_new(FALSE); }
EXPORT HMENU WINAPI CreatePopupMenu(void) { return menu_new(TRUE); }
EXPORT WINBOOL WINAPI IsMenu(HMENU h) { return menu_get(h) != NULL; }

static void item_free(struct item *i, BOOL subs) { if (subs && i->sub) DestroyMenu(i->sub); mem_put(i->text); }
EXPORT WINBOOL WINAPI DestroyMenu(HMENU h)
{
	struct menu *m = menu_want(h);
	if (!m) return FALSE;
	user_lock();
	table[(uint32_t)(ULONG_PTR)h >> 1 & 0x3fff] = NULL;
	user_unlock();
	if (m->wnd) DestroyWindow(m->wnd);
	for (int i = 0; i < m->n; i++) item_free(&m->it[i], TRUE);
	mem_put(m->it);
	mem_put(m);
	return TRUE;
}

/* a line by number, also in the menus below, or by place. `m` becomes the menu it is in */
static struct item *item_of(struct menu **m, UINT id, UINT f)
{
	struct menu *t = *m;
	if (f & MF_BYPOSITION) return id < (UINT)t->n ? &t->it[id] : NULL;
	struct item *weak = NULL;
	struct menu *weakm = NULL;
	for (int i = 0; i < t->n; i++) {
		struct item *k = &t->it[i];
		if (k->sub) {
			struct menu *s = menu_get(k->sub);
			struct item *r = s ? item_of(&s, id, MF_BYCOMMAND) : NULL;
			if (r) { *m = s; return r; }
			if (k->id == id && !weak) { weak = k; weakm = t; }
		} else if (k->id == id && !(k->type & MFT_SEPARATOR && !id)) { *m = t; return k; }
	}
	if (weak) *m = weakm;
	return weak;
}

static void changed(struct menu *m) { m->cx = m->cy = 0; }

/* ---- one description for all calls ----------------------------------------------------------------------------------------------------- */

static void text_set(struct item *i, const void *s, BOOL ansi) { mem_put(i->text); i->text = !s ? NULL : ansi ? wide_of(CP_ACP, s, -1) : wcs_dup(s); }

static BOOL apply(struct item *i, const MENUITEMINFOW *f, BOOL ansi)
{
	UINT mask = f->fMask;
	if (mask & MIIM_TYPE) {
		/* the old way: type tells what dwTypeData is */
		i->type = f->fType & ~(UINT)MFT_BITMAP;
		if (f->fType & MFT_BITMAP) i->bmp = (HBITMAP)f->dwTypeData;
		else if (!(f->fType & (MFT_SEPARATOR | MFT_OWNERDRAW))) text_set(i, f->dwTypeData, ansi);
		else if (f->fType & MFT_OWNERDRAW && !(mask & MIIM_DATA)) i->data = (ULONG_PTR)f->dwTypeData;
	}
	if (mask & MIIM_FTYPE) i->type = f->fType & ~(UINT)MFT_BITMAP;
	if (mask & MIIM_STRING) text_set(i, f->dwTypeData, ansi);
	if (mask & MIIM_STATE) i->state = f->fState & (MFS_GRAYED | MFS_CHECKED | MFS_HILITE | MFS_DEFAULT);
	if (mask & MIIM_ID) i->id = f->wID;
	if (mask & MIIM_SUBMENU) {
		struct menu *s = menu_get(f->hSubMenu);
		if (i->sub && i->sub != f->hSubMenu) DestroyMenu(i->sub);
		i->sub = s ? f->hSubMenu : NULL;
		if (s) s->popup = TRUE;
	}
	if (mask & MIIM_CHECKMARKS) { i->on = f->hbmpChecked; i->off = f->hbmpUnchecked; }
	if (mask & MIIM_DATA) i->data = f->dwItemData;
	if (mask & MIIM_BITMAP && f->cbSize >= sizeof *f) i->bmp = f->hbmpItem;
	if (!(i->type & (MFT_SEPARATOR | MFT_OWNERDRAW)) && !i->text && !i->bmp && !i->sub && mask & (MIIM_TYPE | MIIM_FTYPE | MIIM_STRING)) i->type |= MFT_SEPARATOR;
	return TRUE;
}

static struct item *open_place(struct menu *m, int at)
{
	if (m->n == m->room) {
		void *p = mem_grow(m->it, (SIZE_T)(m->room + 8) * sizeof *m->it);
		if (!p) return NULL;
		m->it = p;
		m->room += 8;
	}
	if (at < 0 || at > m->n) at = m->n;
	memmove(&m->it[at + 1], &m->it[at], (SIZE_T)(m->n - at) * sizeof *m->it);
	memset(&m->it[at], 0, sizeof *m->it);
	m->n++;
	changed(m);
	return &m->it[at];
}

static BOOL insert(HMENU h, UINT at, BOOL bypos, const MENUITEMINFOW *f, BOOL ansi)
{
	struct menu *m = menu_want(h);
	if (!m || !f) return FALSE;
	int pos = -1;
	if (bypos) pos = at < (UINT)m->n ? (int)at : -1;
	else { struct item *i = item_of(&m, at, MF_BYCOMMAND); if (i) pos = (int)(i - m->it); }
	struct item *i = open_place(m, pos);
	return i && apply(i, f, ansi);
}
static BOOL size_ok(UINT n) { return n == sizeof(MENUITEMINFOW) || n == offsetof(MENUITEMINFOW, hbmpItem) ? TRUE : fail(ERROR_INVALID_PARAMETER); }
EXPORT WINBOOL WINAPI InsertMenuItemW(HMENU h, UINT at, WINBOOL bypos, LPCMENUITEMINFOW f) { return f && size_ok(f->cbSize) && insert(h, at, bypos, f, FALSE); }
EXPORT WINBOOL WINAPI InsertMenuItemA(HMENU h, UINT at, WINBOOL bypos, LPCMENUITEMINFOA f) { return f && size_ok(f->cbSize) && insert(h, at, bypos, (const MENUITEMINFOW *)f, TRUE); }

/* MF_* flags of the older calls */
static MENUITEMINFOW from_flags(UINT f, UINT_PTR id, const void *s)
{
	MENUITEMINFOW i = { .cbSize = sizeof i, .fMask = MIIM_FTYPE | MIIM_STATE | MIIM_ID | MIIM_SUBMENU };
	i.fType = f & (MF_MENUBARBREAK | MF_MENUBREAK | MF_RIGHTJUSTIFY | MF_SEPARATOR | MF_OWNERDRAW);
	i.fState = (f & MF_GRAYED || f & MF_DISABLED ? MFS_GRAYED : 0) | (f & MF_CHECKED ? MFS_CHECKED : 0) | (f & MF_HILITE ? MFS_HILITE : 0) | (f & MF_DEFAULT ? MFS_DEFAULT : 0);
	i.wID = (UINT)id;
	if (f & MF_POPUP) i.hSubMenu = (HMENU)id;
	if (f & MF_OWNERDRAW) { i.fMask |= MIIM_DATA; i.dwItemData = (ULONG_PTR)s; }
	else if (f & MF_BITMAP) { i.fMask |= MIIM_BITMAP; i.hbmpItem = (HBITMAP)s; }
	else if (!(f & MF_SEPARATOR)) { i.fMask |= MIIM_STRING; i.dwTypeData = (LPWSTR)s; }
	return i;
}
EXPORT WINBOOL WINAPI AppendMenuW(HMENU h, UINT f, UINT_PTR id, LPCWSTR s) { MENUITEMINFOW i = from_flags(f, id, s); return insert(h, (UINT)-1, TRUE, &i, FALSE); }
EXPORT WINBOOL WINAPI AppendMenuA(HMENU h, UINT f, UINT_PTR id, LPCSTR s) { MENUITEMINFOW i = from_flags(f, id, s); return insert(h, (UINT)-1, TRUE, &i, TRUE); }
EXPORT WINBOOL WINAPI InsertMenuW(HMENU h, UINT at, UINT f, UINT_PTR id, LPCWSTR s) { MENUITEMINFOW i = from_flags(f, id, s); return insert(h, at, (f & MF_BYPOSITION) != 0, &i, FALSE); }
EXPORT WINBOOL WINAPI InsertMenuA(HMENU h, UINT at, UINT f, UINT_PTR id, LPCSTR s) { MENUITEMINFOW i = from_flags(f, id, s); return insert(h, at, (f & MF_BYPOSITION) != 0, &i, TRUE); }

static BOOL modify(HMENU h, UINT at, UINT f, UINT_PTR id, const void *s, BOOL ansi)
{
	struct menu *m = menu_want(h);
	struct item *i = m ? item_of(&m, at, f) : NULL;
	if (!i) return m ? fail(ERROR_MENU_ITEM_NOT_FOUND) : FALSE;
	MENUITEMINFOW n = from_flags(f, id, s);
	if (!(f & MF_BITMAP)) i->bmp = NULL;
	if (f & (MF_BITMAP | MF_OWNERDRAW | MF_SEPARATOR)) text_set(i, NULL, FALSE);
	changed(m);
	return apply(i, &n, ansi);
}
EXPORT WINBOOL WINAPI ModifyMenuW(HMENU h, UINT at, UINT f, UINT_PTR id, LPCWSTR s) { return modify(h, at, f, id, s, FALSE); }
EXPORT WINBOOL WINAPI ModifyMenuA(HMENU h, UINT at, UINT f, UINT_PTR id, LPCSTR s) { return modify(h, at, f, id, s, TRUE); }

static BOOL take_out(HMENU h, UINT at, UINT f, BOOL subs)
{
	struct menu *m = menu_want(h);
	struct item *i = m ? item_of(&m, at, f) : NULL;
	if (!i) return m ? fail(ERROR_MENU_ITEM_NOT_FOUND) : FALSE;
	int k = (int)(i - m->it);
	item_free(i, subs);
	memmove(i, i + 1, (SIZE_T)(m->n - k - 1) * sizeof *i);
	m->n--;
	if (m->focus >= m->n) m->focus = -1;
	changed(m);
	return TRUE;
}
EXPORT WINBOOL WINAPI RemoveMenu(HMENU h, UINT at, UINT f) { return take_out(h, at, f, FALSE); }
EXPORT WINBOOL WINAPI DeleteMenu(HMENU h, UINT at, UINT f) { return take_out(h, at, f, TRUE); }

static BOOL set_item(HMENU h, UINT at, BOOL bypos, const MENUITEMINFOW *f, BOOL ansi)
{
	struct menu *m = menu_want(h);
	struct item *i = m && f && size_ok(f->cbSize) ? item_of(&m, at, bypos ? MF_BYPOSITION : 0) : NULL;
	if (!i) return m ? fail(ERROR_MENU_ITEM_NOT_FOUND) : FALSE;
	/* a state alone needs no new measuring */
	if (f->fMask & ~(UINT)(MIIM_STATE | MIIM_ID | MIIM_DATA)) changed(m);
	return apply(i, f, ansi);
}
EXPORT WINBOOL WINAPI SetMenuItemInfoW(HMENU h, UINT at, WINBOOL bypos, LPCMENUITEMINFOW f) { return set_item(h, at, bypos, f, FALSE); }
EXPORT WINBOOL WINAPI SetMenuItemInfoA(HMENU h, UINT at, WINBOOL bypos, LPCMENUITEMINFOA f) { return set_item(h, at, bypos, (const MENUITEMINFOW *)f, TRUE); }

static BOOL get_item(HMENU h, UINT at, BOOL bypos, MENUITEMINFOW *f, BOOL ansi)
{
	struct menu *m = menu_want(h);
	struct item *i = m && f && size_ok(f->cbSize) ? item_of(&m, at, bypos ? MF_BYPOSITION : 0) : NULL;
	if (!i) return m ? fail(ERROR_MENU_ITEM_NOT_FOUND) : FALSE;
	UINT mask = f->fMask;
	if (mask & MIIM_TYPE && mask & (MIIM_STRING | MIIM_FTYPE | MIIM_BITMAP)) return fail(ERROR_INVALID_PARAMETER);
	if (mask & MIIM_FTYPE) f->fType = i->type;
	BOOL text = mask & MIIM_STRING;
	if (mask & MIIM_TYPE) {
		f->fType = i->type;
		if (i->bmp && !(i->type & (MFT_SEPARATOR | MFT_OWNERDRAW)) && !i->text) { f->fType |= MFT_BITMAP; f->dwTypeData = (LPWSTR)i->bmp; }
		else if (i->type & (MFT_SEPARATOR | MFT_OWNERDRAW)) { if (i->type & MFT_OWNERDRAW) f->dwTypeData = (LPWSTR)i->data; else { if (f->dwTypeData && f->cch) { if (ansi) *(char *)f->dwTypeData = 0; else *f->dwTypeData = 0; } f->cch = 0; } }
		else text = TRUE;
	}
	if (text) {
		const WCHAR *s = i->text ? i->text : L"";
		AUTOFREE char *a = ansi ? ansi_of(CP_ACP, s, -1) : NULL;
		UINT n = ansi ? (UINT)strlen(a) : (UINT)wcslen(s);
		if (f->dwTypeData && f->cch) {
			UINT k = min(n, f->cch - 1);
			if (ansi) { memcpy(f->dwTypeData, a, k); ((char *)f->dwTypeData)[k] = 0; } else { memcpy(f->dwTypeData, s, k * 2); f->dwTypeData[k] = 0; }
			f->cch = k;
		} else f->cch = n;
	}
	if (mask & MIIM_STATE) f->fState = i->state;
	if (mask & MIIM_ID) f->wID = i->id;
	if (mask & MIIM_SUBMENU) f->hSubMenu = i->sub;
	if (mask & MIIM_CHECKMARKS) { f->hbmpChecked = i->on; f->hbmpUnchecked = i->off; }
	if (mask & MIIM_DATA) f->dwItemData = i->data;
	if (mask & MIIM_BITMAP && f->cbSize >= sizeof *f) f->hbmpItem = i->bmp;
	return TRUE;
}
EXPORT WINBOOL WINAPI GetMenuItemInfoW(HMENU h, UINT at, WINBOOL bypos, LPMENUITEMINFOW f) { return get_item(h, at, bypos, f, FALSE); }
EXPORT WINBOOL WINAPI GetMenuItemInfoA(HMENU h, UINT at, WINBOOL bypos, LPMENUITEMINFOA f) { return get_item(h, at, bypos, (MENUITEMINFOW *)f, TRUE); }

EXPORT int WINAPI GetMenuItemCount(HMENU h) { struct menu *m = menu_want(h); return m ? m->n : -1; }
EXPORT UINT WINAPI GetMenuItemID(HMENU h, int at) { struct menu *m = menu_want(h); return m && at >= 0 && at < m->n && !m->it[at].sub ? m->it[at].id : (UINT)-1; }
EXPORT HMENU WINAPI GetSubMenu(HMENU h, int at) { struct menu *m = menu_want(h); return m && at >= 0 && at < m->n ? m->it[at].sub : NULL; }
EXPORT UINT WINAPI GetMenuState(HMENU h, UINT at, UINT f)
{
	struct menu *m = menu_want(h);
	const struct item *i = m ? item_of(&m, at, f) : NULL;
	if (!i) return (UINT)-1;
	UINT s = i->type | i->state | (i->bmp && !i->text ? MF_BITMAP : 0);
	if (i->sub) { const struct menu *k = menu_get(i->sub); return (s & 0xff) | MF_POPUP | (UINT)((k ? k->n : 0) & 0xff) << 8; }
	return s;
}
EXPORT int WINAPI GetMenuStringW(HMENU h, UINT at, LPWSTR o, int max, UINT f)
{
	struct menu *m = menu_want(h);
	const struct item *i = m ? item_of(&m, at, f) : NULL;
	if (o && max > 0) *o = 0;
	if (!i || !i->text) return 0;
	if (!o || max <= 0) return (int)wcslen(i->text);
	wcs_copy(o, i->text, max);
	return (int)wcslen(o);
}
EXPORT int WINAPI GetMenuStringA(HMENU h, UINT at, LPSTR o, int max, UINT f)
{
	struct menu *m = menu_want(h);
	const struct item *i = m ? item_of(&m, at, f) : NULL;
	if (o && max > 0) *o = 0;
	if (!i || !i->text) return 0;
	AUTOFREE char *a = ansi_of(CP_ACP, i->text, -1);
	int n = (int)strlen(a);
	if (!o || max <= 0) return n;
	n = min(n, max - 1);
	memcpy(o, a, (SIZE_T)n);
	o[n] = 0;
	return n;
}
EXPORT DWORD WINAPI CheckMenuItem(HMENU h, UINT at, UINT f)
{
	struct menu *m = menu_want(h);
	struct item *i = m ? item_of(&m, at, f) : NULL;
	if (!i) return (DWORD)-1;
	DWORD old = i->state & MFS_CHECKED;
	i->state = (i->state & ~(UINT)MFS_CHECKED) | (f & MF_CHECKED);
	return old;
}
EXPORT WINBOOL WINAPI CheckMenuRadioItem(HMENU h, UINT first, UINT last, UINT which, UINT f)
{
	struct menu *m = menu_want(h);
	BOOL ok = FALSE;
	if (!m) return FALSE;
	for (UINT k = first; k <= last && k - first < 0x10000; k++) {
		struct menu *t = m;
		struct item *i = item_of(&t, k, f);
		if (!i || i->type & MFT_SEPARATOR) continue;
		if (k == which) { i->state |= MFS_CHECKED; i->type |= MFT_RADIOCHECK; ok = TRUE; } else i->state &= ~(UINT)MFS_CHECKED;
	}
	return ok;
}
EXPORT WINBOOL WINAPI EnableMenuItem(HMENU h, UINT at, UINT f)
{
	struct menu *m = menu_want(h);
	struct item *i = m ? item_of(&m, at, f) : NULL;
	if (!i) return -1;
	int old = i->state & (MF_GRAYED | MF_DISABLED);
	i->state = (i->state & ~(UINT)(MF_GRAYED | MF_DISABLED)) | (f & (MF_GRAYED | MF_DISABLED));
	/* closing by the desktop's button follows the system menu */
	if (m->system && i->id == SC_CLOSE && (UINT)old != (f & (MF_GRAYED | MF_DISABLED))) { struct wnd *w = wnd_peek(m->owner); if (w && !has_frame(w)) redraw_frame(w); }
	return old;
}
EXPORT WINBOOL WINAPI SetMenuItemBitmaps(HMENU h, UINT at, UINT f, HBITMAP off, HBITMAP on)
{
	struct menu *m = menu_want(h);
	struct item *i = m ? item_of(&m, at, f) : NULL;
	if (!i) return FALSE;
	i->off = off;
	i->on = on;
	return TRUE;
}
EXPORT LONG WINAPI GetMenuCheckMarkDimensions(void) { return MAKELONG(metric(SM_CXMENUCHECK), metric(SM_CYMENUCHECK)); }
EXPORT WINBOOL WINAPI SetMenuDefaultItem(HMENU h, UINT at, UINT bypos)
{
	struct menu *m = menu_want(h);
	if (!m) return FALSE;
	for (int i = 0; i < m->n; i++) m->it[i].state &= ~(UINT)MFS_DEFAULT;
	if (at == (UINT)-1) return TRUE;
	struct item *i = item_of(&m, at, bypos ? MF_BYPOSITION : 0);
	if (!i) return fail(ERROR_MENU_ITEM_NOT_FOUND);
	i->state |= MFS_DEFAULT;
	changed(m);
	return TRUE;
}
EXPORT UINT WINAPI GetMenuDefaultItem(HMENU h, UINT bypos, UINT f)
{
	struct menu *m = menu_want(h);
	for (int i = 0; m && i < m->n; i++) {
		const struct item *k = &m->it[i];
		if (!(k->state & MFS_DEFAULT)) continue;
		if (k->state & (MF_GRAYED | MF_DISABLED) && !(f & GMDI_USEDISABLED)) return (UINT)-1;
		if (k->sub && f & GMDI_GOINTOPOPUPS) { UINT r = GetMenuDefaultItem(k->sub, bypos, f); if (r != (UINT)-1) return r; }
		return bypos ? (UINT)i : k->id;
	}
	return (UINT)-1;
}
EXPORT WINBOOL WINAPI SetMenuInfo(HMENU h, LPCMENUINFO f)
{
	struct menu *m = menu_want(h);
	if (!m || !f || f->cbSize != sizeof *f) return FALSE;
	if (f->fMask & MIM_STYLE) m->style = f->dwStyle;
	if (f->fMask & MIM_MAXHEIGHT) m->maxh = f->cyMax;
	if (f->fMask & MIM_BACKGROUND) m->back = f->hbrBack;
	if (f->fMask & MIM_HELPID) m->help = f->dwContextHelpID;
	if (f->fMask & MIM_MENUDATA) m->data = f->dwMenuData;
	if (f->fMask & MIM_APPLYTOSUBMENUS) for (int i = 0; i < m->n; i++) if (m->it[i].sub) SetMenuInfo(m->it[i].sub, f);
	changed(m);
	return TRUE;
}
EXPORT WINBOOL WINAPI GetMenuInfo(HMENU h, LPMENUINFO f)
{
	struct menu *m = menu_want(h);
	if (!m || !f || f->cbSize != sizeof *f) return FALSE;
	if (f->fMask & MIM_STYLE) f->dwStyle = m->style;
	if (f->fMask & MIM_MAXHEIGHT) f->cyMax = m->maxh;
	if (f->fMask & MIM_BACKGROUND) f->hbrBack = m->back;
	if (f->fMask & MIM_HELPID) f->dwContextHelpID = m->help;
	if (f->fMask & MIM_MENUDATA) f->dwMenuData = m->data;
	return TRUE;
}
EXPORT WINBOOL WINAPI SetMenuContextHelpId(HMENU h, DWORD v) { struct menu *m = menu_want(h); if (m) m->help = v; return m != NULL; }
EXPORT DWORD WINAPI GetMenuContextHelpId(HMENU h) { struct menu *m = menu_want(h); return m ? m->help : 0; }
EXPORT WINBOOL WINAPI ChangeMenuW(HMENU h, UINT cmd, LPCWSTR s, UINT id, UINT f)
{
	if (f & MF_APPEND) return AppendMenuW(h, f & ~(UINT)MF_APPEND, id, s);
	if (f & MF_DELETE) return DeleteMenu(h, cmd, f & ~(UINT)MF_DELETE);
	if (f & MF_CHANGE) return ModifyMenuW(h, cmd, f & ~(UINT)MF_CHANGE, id, s);
	if (f & MF_REMOVE) return RemoveMenu(h, f & MF_BYPOSITION ? cmd : id, f & ~(UINT)MF_REMOVE);
	return InsertMenuW(h, cmd, f, id, s);
}
EXPORT WINBOOL WINAPI ChangeMenuA(HMENU h, UINT cmd, LPCSTR s, UINT id, UINT f)
{
	AUTOFREE WCHAR *w = s && !(f & (MF_BITMAP | MF_OWNERDRAW | MF_SEPARATOR)) ? wide_of(CP_ACP, s, -1) : NULL;
	return ChangeMenuW(h, cmd, w ? w : (LPCWSTR)s, id, f);
}

/* ---- from resources -------------------------------------------------------------------------------------------------------------------------- */

/* the classic template: flags, number unless a popup, text */
static const BYTE *load_old(struct menu *m, const BYTE *p, const BYTE *e)
{
	for (;;) {
		if (p + 4 > e) return NULL;
		WORD f = *(const WORD *)p, id = 0;
		p += 2;
		if (!(f & MF_POPUP)) { id = *(const WORD *)p; p += 2; }
		const WCHAR *s = (const WCHAR *)p;
		while (p + 2 <= e && *(const WCHAR *)p) p += 2;
		p += 2;
		struct item *i = open_place(m, -1);
		if (!i) return NULL;
		i->type = f & (MF_MENUBARBREAK | MF_MENUBREAK | MF_RIGHTJUSTIFY);
		i->state = f & (MF_GRAYED | MF_DISABLED | MF_CHECKED);
		i->id = id;
		if (*s) text_set(i, s, FALSE); else if (!(f & MF_POPUP)) i->type |= MFT_SEPARATOR;
		if (f & MF_POPUP) {
			HMENU h = menu_new(TRUE);
			int at = (int)(i - m->it);
			if (!h) return NULL;
			m->it[at].sub = h;
			p = load_old(menu_get(h), p, e);
			if (!p) return NULL;
		}
		if (f & 0x80) return p;
	}
}
/* MENUEX: type, state, number, flags, text; numbers begin at multiples of four */
static const BYTE *load_ex(struct menu *m, const BYTE *p, const BYTE *e, const BYTE *base)
{
	for (;;) {
		if (p + 14 > e) return NULL;
		DWORD type = *(const DWORD *)p, state = *(const DWORD *)(p + 4), id = *(const DWORD *)(p + 8);
		WORD f = *(const WORD *)(p + 12);
		p += 14;
		const WCHAR *s = (const WCHAR *)p;
		while (p + 2 <= e && *(const WCHAR *)p) p += 2;
		p += 2;
		p = base + ((p - base + 3) & ~3);
		struct item *i = open_place(m, -1);
		if (!i) return NULL;
		i->type = type;
		i->state = state;
		i->id = id;
		if (*s) text_set(i, s, FALSE); else if (!(f & 1)) i->type |= MFT_SEPARATOR;
		if (f & 1) {
			HMENU h = menu_new(TRUE);
			int at = (int)(i - m->it);
			struct menu *k = menu_get(h);
			if (!k) return NULL;
			m->it[at].sub = h;
			k->help = *(const DWORD *)p;
			p = load_ex(k, p + 4, e, base);
			if (!p) return NULL;
		}
		if (f & 0x80) return p;
	}
}
static HMENU load(const void *t, SIZE_T size)
{
	const WORD *v = t;
	if (!v) return NULL;
	HMENU h = menu_new(FALSE);
	struct menu *m = menu_get(h);
	if (!m) return NULL;
	const BYTE *p = (const BYTE *)t + 4 + v[1], *e = size ? (const BYTE *)t + size : (const BYTE *)~(ULONG_PTR)0;
	if (v[0] == 1) load_ex(m, p, e, t); else load_old(m, p, e);
	return h;
}
EXPORT HMENU WINAPI LoadMenuIndirectW(const MENUTEMPLATEW *t) { return load(t, 0); }
EXPORT HMENU WINAPI LoadMenuIndirectA(const MENUTEMPLATEA *t) { return load(t, 0); }
EXPORT HMENU WINAPI LoadMenuW(HINSTANCE m, LPCWSTR n)
{
	HRSRC r = FindResourceW(m, n, (LPCWSTR)RT_MENU);
	return r ? load(LockResource(LoadResource(m, r)), SizeofResource(m, r)) : NULL;
}
EXPORT HMENU WINAPI LoadMenuA(HINSTANCE m, LPCSTR n) { AUTOFREE WCHAR *w = IS_INTRESOURCE(n) ? NULL : wide_of(CP_ACP, n, -1); return LoadMenuW(m, w ? w : (LPCWSTR)n); }

/* ---- the menu of the title bar --------------------------------------------------------------------------------------------------------------- */

HMENU system_menu(struct wnd *w, BOOL revert)
{
	if (revert && w->sysmenu) { DestroyMenu(w->sysmenu); w->sysmenu = NULL; }
	if (!w->sysmenu) {
		static const struct { WORD id; const WCHAR *s; } line[] = { { SC_RESTORE, L"&Restore" }, { SC_MOVE, L"&Move" }, { SC_SIZE, L"&Size" }, { SC_MINIMIZE, L"Mi&nimize" }, { SC_MAXIMIZE, L"Ma&ximize" }, { 0, NULL }, { SC_CLOSE, L"&Close\tAlt+F4" } };
		w->sysmenu = menu_new(TRUE);
		struct menu *m = menu_get(w->sysmenu);
		if (!m) return NULL;
		for (int i = 0; i < COUNT(line); i++) AppendMenuW(m->h, line[i].s ? 0 : MF_SEPARATOR, line[i].id, line[i].s);
		if (w->style & WS_CHILD) ModifyMenuW(m->h, SC_CLOSE, 0, SC_CLOSE, L"&Close\tCtrl+F4");
		m->system = TRUE;
		m->owner = w->h;
		SetMenuDefaultItem(m->h, SC_CLOSE, FALSE);
		if (w->cls->style & CS_NOCLOSE) EnableMenuItem(m->h, SC_CLOSE, MF_GRAYED);
	}
	return w->sysmenu;
}
static void system_menu_states(struct wnd *w)
{
	HMENU m = w->sysmenu;
	BOOL small = (w->style & WS_MINIMIZE) != 0, big = (w->style & WS_MAXIMIZE) != 0;
	EnableMenuItem(m, SC_RESTORE, small || big ? MF_ENABLED : MF_GRAYED);
	EnableMenuItem(m, SC_MOVE, big ? MF_GRAYED : MF_ENABLED);
	EnableMenuItem(m, SC_SIZE, small || big || !(w->style & WS_THICKFRAME) ? MF_GRAYED : MF_ENABLED);
	EnableMenuItem(m, SC_MINIMIZE, small || !(w->style & WS_MINIMIZEBOX) ? MF_GRAYED : MF_ENABLED);
	EnableMenuItem(m, SC_MAXIMIZE, big || !(w->style & WS_MAXIMIZEBOX) ? MF_GRAYED : MF_ENABLED);
}
EXPORT HMENU WINAPI GetSystemMenu(HWND h, WINBOOL revert)
{
	struct wnd *w = wnd_get(h);
	if (!w || !(w->style & WS_SYSMENU)) return NULL;
	HMENU m = system_menu(w, revert);
	return revert ? NULL : m;
}
EXPORT WINBOOL WINAPI SetSystemMenu(HWND h, HMENU m) { struct wnd *w = wnd_get(h); struct menu *k = menu_want(m); if (!w || !k) return FALSE; w->sysmenu = m; k->system = TRUE; k->owner = h; return TRUE; }

/* a child has a number in that place, and controls tell themselves apart by it */
EXPORT HMENU WINAPI GetMenu(HWND h) { struct wnd *w = wnd_get(h); return !w ? NULL : w->style & WS_CHILD ? (HMENU)GetWindowLongPtrW(h, GWLP_ID) : w->menu; }
EXPORT WINBOOL WINAPI SetMenu(HWND h, HMENU m)
{
	struct wnd *w = wnd_get(h);
	if (!w || w->style & WS_CHILD || (m && !menu_want(m))) return FALSE;
	w->menu = m;
	struct menu *k = menu_get(m);
	if (k) { k->owner = h; changed(k); }
	SetWindowPos(h, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
	return TRUE;
}
EXPORT WINBOOL WINAPI DrawMenuBar(HWND h)
{
	struct wnd *w = wnd_get(h);
	struct menu *m = w && !(w->style & WS_CHILD) ? menu_get(w->menu) : NULL;
	if (!w) return FALSE;
	if (m) { changed(m); SetWindowPos(h, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED); }
	return TRUE;
}

/* ---- measuring --------------------------------------------------------------------------------------------------------------------------------- */

static BOOL own_bitmap(HBITMAP b) { return b && ((ULONG_PTR)b > 12) && b != (HBITMAP)-1; }

static SIZE picture(const struct item *i)
{
	SIZE s = { 0, 0 };
	BITMAP b;
	if (own_bitmap(i->bmp) && GetObjectW(i->bmp, sizeof b, &b)) { s.cx = b.bmWidth; s.cy = b.bmHeight; }
	else if (i->bmp && i->bmp != HBMMENU_CALLBACK) s.cx = s.cy = metric(SM_CYMENUSIZE);
	return s;
}
static SIZE ask_size(struct item *i, HWND owner, int cy)
{
	MEASUREITEMSTRUCT q = { ODT_MENU, 0, i->id, 0, (UINT)cy, i->data };
	SendMessageW(owner, WM_MEASUREITEM, 0, (LPARAM)&q);
	return (SIZE){ (LONG)q.itemWidth, (LONG)q.itemHeight };
}

static HFONT bold_font(void)
{
	static HFONT f;
	static int at;
	if (!f || at != dpi_now()) { LOGFONTW l = ncm()->lfMenuFont; l.lfWeight = FW_BOLD; f = CreateFontIndirectW(&l); at = dpi_now(); }
	return f;
}

/* the bar: lines wrap when the window is narrow. Rectangles count from its left upper corner */
static int bar_layout(struct wnd *w, struct menu *m, int width)
{
	int x = 0, y = 0, row = metric(SM_CYMENU) - 1, pad = scale(7);
	if (m->cx == width && m->cy) return m->cy;
	HDC dc = CreateCompatibleDC(NULL);
	HGDIOBJ o = SelectObject(dc, gui_font(0));
	int right = -1;
	for (int i = 0; i < m->n; i++) {
		struct item *t = &m->it[i];
		int cx = 0, cy = row;
		if (t->type & MFT_OWNERDRAW) { SIZE s = ask_size(t, w->h, row); cx = s.cx + 2 * pad - pad; cy = max(cy, s.cy); }
		else {
			SIZE p = picture(t);
			if (p.cx) { cx = p.cx + (t->text ? scale(4) : 0); cy = max(cy, p.cy); }
			if (t->text) { RECT r = { 0, 0, 0, 0 }; DrawTextW(dc, t->text, -1, &r, DT_SINGLELINE | DT_CALCRECT); cx += r.right; }
			cx += own_bitmap(t->bmp) || !t->bmp ? 2 * pad : 0;
			if (t->type & MFT_SEPARATOR) cx = pad;
		}
		if ((x + cx > width && x) || (i && t->type & (MFT_MENUBREAK | MFT_MENUBARBREAK))) { x = 0; y += row; }
		t->r = (RECT){ x, y, x + cx, y + cy };
		if (t->type & MFT_RIGHTJUSTIFY && right < 0) right = i;
		x += cx;
	}
	/* from the first one marked so on they stand at the right end */
	if (right >= 0 && x < width) for (int i = right, d = width - x; i < m->n; i++) if (m->it[i].r.top == y) { m->it[i].r.left += d; m->it[i].r.right += d; }
	SelectObject(dc, o);
	DeleteDC(dc);
	m->cx = width;
	m->cy = y + row + 1;
	return m->cy;
}
int menu_bar_height(struct wnd *w, int width) { struct menu *m = menu_get(w->menu); return m && m->n ? bar_layout(w, m, width) : m ? metric(SM_CYMENU) : 0; }

/* the parts of a popup: marks at the left, text, keys behind the tab, arrow of a menu below */
#define EDGE 1
static int gutter(const struct menu *m) { return m->style & MNS_NOCHECK && !(m->style & MNS_CHECKORBMP) ? scale(8) : metric(SM_CXMENUCHECK) + scale(13); }

static void popup_layout(struct menu *m, HWND owner)
{
	int y = EDGE + scale(2), row = max(metric(SM_CYMENUSIZE) + scale(3), text_height(gui_font(0)) + scale(6)), top = y, x0 = EDGE + scale(2), colw = 0, first = 0, keys = 0, texts = 0, tall = 0;
	if (m->cx) return;
	HDC dc = CreateCompatibleDC(NULL);
	HGDIOBJ o = SelectObject(dc, gui_font(0));
	int left = gutter(m), right = metric(SM_CXMENUCHECK) + scale(8);
	for (int i = 0; i <= m->n; i++) {
		struct item *t = i < m->n ? &m->it[i] : NULL;
		if (!t || (i && t->type & (MFT_MENUBREAK | MFT_MENUBARBREAK))) {
			/* a column is complete */
			colw = max(colw, left + texts + (keys ? scale(16) + keys : 0) + right);
			for (int k = first; k < i; k++) { m->it[k].r.left = x0; m->it[k].r.right = x0 + colw; m->it[k].tabx = x0 + left + texts + scale(16); }
			tall = max(tall, y);
			if (!t) break;
			x0 += colw + (t->type & MFT_MENUBARBREAK ? scale(3) : 0);
			y = top;
			colw = keys = texts = 0;
			first = i;
		}
		int cy = row;
		if (t->type & MFT_OWNERDRAW) { SIZE s = ask_size(t, owner, row); colw = max(colw, s.cx + metric(SM_CXMENUCHECK) + scale(4)); cy = s.cy ? s.cy : row; }
		else if (t->type & MFT_SEPARATOR) cy = scale(7);
		else {
			SIZE p = picture(t);
			if (t->text) {
				RECT r = { 0, 0, 0, 0 };
				const WCHAR *tab = wcschr(t->text, '\t');
				if (t->state & MFS_DEFAULT) SelectObject(dc, bold_font());
				DrawTextW(dc, t->text, tab ? (int)(tab - t->text) : -1, &r, DT_SINGLELINE | DT_CALCRECT);
				int extra = p.cx && !(m->style & MNS_CHECKORBMP) && p.cx > metric(SM_CXMENUCHECK) + scale(8) ? p.cx + scale(4) : 0;
				texts = max(texts, r.right + extra);
				if (tab) { r = (RECT){ 0, 0, 0, 0 }; DrawTextW(dc, tab + 1, -1, &r, DT_SINGLELINE | DT_CALCRECT); keys = max(keys, r.right); }
				if (t->state & MFS_DEFAULT) SelectObject(dc, gui_font(0));
			} else texts = max(texts, p.cx);
			cy = max(cy, p.cy + scale(4));
		}
		t->r = (RECT){ x0, y, x0, y + cy };
		y += cy;
	}
	SelectObject(dc, o);
	DeleteDC(dc);
	m->cx = x0 + colw + EDGE + scale(2);
	m->cy = tall + EDGE + scale(2);
}

/* ---- drawing --------------------------------------------------------------------------------------------------------------------------------------- */

static void fill(HDC dc, const RECT *r, COLORREF c) { COLORREF o = SetBkColor(dc, c); ExtTextOutW(dc, 0, 0, ETO_OPAQUE, r, NULL, 0, NULL); SetBkColor(dc, o); }

static void draw_picture(HDC dc, HBITMAP b, const RECT *r, BOOL grey)
{
	BITMAP i;
	if (!own_bitmap(b)) {
		static const signed char which[13] = { -1, 4, 3, 1, -1, 0, 0, 1, -2, -3, -4, -5, -6 };
		int k = (int)(ULONG_PTR)b;
		if (k > 0 && k < 12 && which[k] >= 0) draw_caption_button(dc, r, which[k], DFCS_TRANSPARENT | (grey ? DFCS_INACTIVE : 0));
		return;
	}
	if (!GetObjectW(b, sizeof i, &i)) return;
	HDC m = CreateCompatibleDC(dc);
	HGDIOBJ o = SelectObject(m, b);
	int x = r->left + (rc_w(r) - i.bmWidth) / 2, y = r->top + (rc_h(r) - i.bmHeight) / 2;
	/* 32 bits: the program means the alpha it put there, if there is any */
	BLENDFUNCTION f = { AC_SRC_OVER, 0, grey ? 128 : 255, AC_SRC_ALPHA };
	if (i.bmBitsPixel != 32 || !GdiAlphaBlend(dc, x, y, i.bmWidth, i.bmHeight, m, 0, 0, i.bmWidth, i.bmHeight, f)) BitBlt(dc, x, y, i.bmWidth, i.bmHeight, m, 0, 0, SRCCOPY);
	SelectObject(m, o);
	DeleteDC(m);
}

static void draw_item(struct menu *m, int k, HDC dc, POINT org, HWND owner, BOOL chosen, BOOL bar)
{
	struct item *t = &m->it[k];
	RECT r = rc_move(t->r, org.x, org.y);
	BOOL grey = (t->state & (MF_GRAYED | MF_DISABLED)) != 0;
	chosen = chosen || t->state & MFS_HILITE;
	if (t->type & MFT_OWNERDRAW) {
		DRAWITEMSTRUCT d = { .CtlType = ODT_MENU, .itemID = t->id, .itemAction = ODA_DRAWENTIRE, .hwndItem = (HWND)m->h, .hDC = dc, .rcItem = r, .itemData = t->data,
			.itemState = (chosen ? ODS_SELECTED : 0) | (grey ? ODS_GRAYED | ODS_DISABLED : 0) | (t->state & MFS_CHECKED ? ODS_CHECKED : 0) | (t->state & MFS_DEFAULT ? ODS_DEFAULT : 0) };
		int s = SaveDC(dc);
		SelectObject(dc, gui_font(0));
		SendMessageW(owner, WM_DRAWITEM, 0, (LPARAM)&d);
		RestoreDC(dc, s);
		if (t->sub && !bar) { RECT a = { r.right - metric(SM_CXMENUCHECK), r.top, r.right, r.bottom }; draw_arrow(dc, &a, 3, GetSysColor(grey ? COLOR_GRAYTEXT : COLOR_MENUTEXT)); }
		return;
	}
	COLORREF face = bar ? (chosen ? RGB(204, 232, 255) : RGB(255, 255, 255)) : chosen ? RGB(144, 200, 246) : RGB(242, 242, 242);
	if (chosen && !bar && grey) face = RGB(230, 230, 230);
	if (chosen || !m->back) fill(dc, &r, face); else FillRect(dc, &r, m->back);
	if (t->type & MFT_SEPARATOR) { if (!bar) { RECT l = { r.left + gutter(m) - scale(4), (r.top + r.bottom) / 2, r.right - scale(2), (r.top + r.bottom) / 2 + 1 }; fill(dc, &l, RGB(215, 215, 215)); } return; }
	SetBkMode(dc, TRANSPARENT);
	SetTextColor(dc, grey ? RGB(109, 109, 109) : RGB(0, 0, 0));
	HGDIOBJ of = SelectObject(dc, t->state & MFS_DEFAULT && !bar ? bold_font() : gui_font(0));
	if (bar) {
		SIZE p = picture(t);
		if (p.cx) { RECT q = r; if (t->text) { q.left += scale(7); q.right = q.left + p.cx; } if (t->bmp != HBMMENU_CALLBACK) draw_picture(dc, t->bmp, &q, grey); r.left += p.cx + (t->text ? scale(4) : 0); }
		if (t->text) DrawTextW(dc, t->text, -1, &r, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
		SelectObject(dc, of);
		return;
	}
	/* mark or picture in front, text, keys, arrow */
	int g = gutter(m), c = metric(SM_CXMENUCHECK);
	RECT q = { r.left + scale(3), r.top, r.left + scale(3) + c + scale(4), r.bottom };
	SIZE p = picture(t);
	BOOL wide = p.cx > c + scale(8);
	if (t->bmp == HBMMENU_CALLBACK) {
		DRAWITEMSTRUCT d = { .CtlType = ODT_MENU, .itemID = t->id, .itemAction = ODA_DRAWENTIRE, .hwndItem = (HWND)m->h, .hDC = dc, .rcItem = q, .itemData = t->data, .itemState = (chosen ? ODS_SELECTED : 0) | (grey ? ODS_GRAYED : 0) };
		int s = SaveDC(dc);
		SendMessageW(owner, WM_DRAWITEM, 0, (LPARAM)&d);
		RestoreDC(dc, s);
	}
	if (t->state & MFS_CHECKED) {
		RECT b = q;
		if (t->on) draw_picture(dc, t->on, &b, grey);
		else {
			COLORREF ink = grey ? RGB(109, 109, 109) : RGB(0, 0, 0);
			if (!p.cx || wide) { InflateRect(&b, 0, -scale(1)); fill(dc, &b, chosen ? RGB(86, 176, 250) : RGB(145, 201, 247)); }
			if (t->type & MFT_RADIOCHECK) { HBRUSH h = CreateSolidBrush(ink); HGDIOBJ o = SelectObject(dc, h), o2 = SelectObject(dc, GetStockObject(NULL_PEN)); int s = scale(6), x = (b.left + b.right - s) / 2, y = (b.top + b.bottom - s) / 2; Ellipse(dc, x, y, x + s + 1, y + s + 1); SelectObject(dc, o); SelectObject(dc, o2); DeleteObject(h); }
			else { int s = min(c, rc_h(&b)); RECT k2 = { (b.left + b.right - s) / 2, (b.top + b.bottom - s) / 2, 0, 0 }; k2.right = k2.left + s; k2.bottom = k2.top + s; draw_check(dc, &k2, ink); }
		}
	} else if (t->off) draw_picture(dc, t->off, &q, grey);
	RECT x = { r.left + g, r.top, r.right, r.bottom };
	if (p.cx && t->bmp != HBMMENU_CALLBACK && !(t->state & MFS_CHECKED && !wide && !(m->style & MNS_CHECKORBMP) && t->on)) {
		if (wide || !t->text) { RECT b = { x.left, r.top, x.left + p.cx, r.bottom }; draw_picture(dc, t->bmp, &b, grey); x.left += p.cx + scale(4); } else draw_picture(dc, t->bmp, &q, grey);
	}
	if (t->text) {
		const WCHAR *tab = wcschr(t->text, '\t');
		DrawTextW(dc, t->text, tab ? (int)(tab - t->text) : -1, &x, DT_SINGLELINE | DT_VCENTER);
		if (tab) { x.left = org.x + t->tabx; DrawTextW(dc, tab + 1, -1, &x, DT_SINGLELINE | DT_VCENTER); }
	}
	if (t->sub) { RECT a = { r.right - c, r.top, r.right, r.bottom }; draw_arrow(dc, &a, 3, grey ? RGB(109, 109, 109) : RGB(0, 0, 0)); }
	SelectObject(dc, of);
}

void menu_bar_paint(struct wnd *w, HDC dc, const RECT *r)
{
	struct menu *m = menu_get(w->menu);
	if (!m) return;
	bar_layout(w, m, rc_w(r));
	if (m->back) FillRect(dc, r, m->back); else fill(dc, r, RGB(255, 255, 255));
	POINT o = { r->left, r->top };
	for (int i = 0; i < m->n; i++) draw_item(m, i, dc, o, w->h, m->focus == i, TRUE);
}

static LRESULT CALLBACK popup_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
	struct menu *m = menu_get((HMENU)GetWindowLongPtrW(h, 0));
	switch (msg) {
	case WM_CREATE: SetWindowLongPtrW(h, 0, (LONG_PTR)((CREATESTRUCTW *)lp)->lpCreateParams); return 0;
	case WM_ERASEBKGND: return 1;
	case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
	case MN_GETHMENU: return (LRESULT)(m ? m->h : NULL);
	case WM_PAINT: case WM_PRINTCLIENT: {
		PAINTSTRUCT p;
		HDC dc = msg == WM_PAINT ? BeginPaint(h, &p) : (HDC)wp;
		RECT r;
		GetClientRect(h, &r);
		if (m) {
			HBRUSH e = CreateSolidBrush(RGB(160, 160, 160));
			FrameRect(dc, &r, e);
			DeleteObject(e);
			InflateRect(&r, -1, -1);
			if (m->back) FillRect(dc, &r, m->back); else fill(dc, &r, RGB(242, 242, 242));
			for (int i = 0; i < m->n; i++) {
				if (i && m->it[i].type & MFT_MENUBARBREAK) { RECT l = { m->it[i].r.left - scale(2), scale(4), m->it[i].r.left - scale(2) + 1, r.bottom - scale(4) }; fill(dc, &l, RGB(215, 215, 215)); }
				draw_item(m, i, dc, (POINT){ 0, -(int)GetWindowLongPtrW(h, 16) }, (HWND)GetWindowLongPtrW(h, 8), m->focus == i, FALSE);
			}
			/* more than the screen holds: marks at both ends */
			RECT all;
			GetClientRect(h, &all);
			if (m->cy > all.bottom) {
				RECT a = { all.left + 1, all.top + 1, all.right - 1, all.top + scale(14) }, b = { all.left + 1, all.bottom - scale(14), all.right - 1, all.bottom - 1 };
				fill(dc, &a, RGB(242, 242, 242)); fill(dc, &b, RGB(242, 242, 242));
				draw_arrow(dc, &a, 0, RGB(0, 0, 0)); draw_arrow(dc, &b, 1, RGB(0, 0, 0));
			}
		}
		if (msg == WM_PAINT) EndPaint(h, &p);
		return 0;
	}
	case WM_NCDESTROY: if (m && m->wnd == h) m->wnd = NULL; break;
	}
	return DefWindowProcW(h, msg, wp, lp);
}
void menus_register(void) { class_system(MAKEINTRESOURCEW(32768), CS_DBLCLKS | CS_SAVEBITS | CS_DROPSHADOW, popup_proc, 3 * sizeof(LONG_PTR), (HCURSOR)(ULONG_PTR)32512, NULL); }

/* ---- choosing ------------------------------------------------------------------------------------------------------------------------------------------ */

/* one row of open menus: 0 is the bar or the first popup */
struct track {
	struct wnd *w;                          /* gets the messages */
	HWND h;
	HMENU open[32];
	int n;                                  /* how many are open */
	BOOL bar, sys;                          /* open[0] is the bar; or: it is the system menu of a window with a bar */
	UINT f;                                 /* TPM_* */
	BOOL end;
	UINT cmd;
	BOOL done;                              /* cmd was chosen */
	HMENU from; int at;                     /* where */
	BOOL keys;
	HWND wait; int waititem;                /* a menu below that opens after a moment */
};
static struct track *current;

static POINT origin(const struct track *t, int level)
{
	const struct menu *m = menu_get(t->open[level]);
	if (!m) return (POINT){ 0, 0 };
	if (!level && t->bar) { RECT r = wnd_screen(t->w), b = menu_rect(t->w); return (POINT){ r.left + b.left, r.top + b.top }; }
	const struct wnd *w = wnd_peek(m->wnd);
	if (!w) return (POINT){ 0, 0 };
	return (POINT){ w->r.left, w->r.top - (int)GetWindowLongPtrW(w->h, 16) };
}
static void again(struct track *t, int level)
{
	struct menu *m = menu_get(t->open[level]);
	if (!m) return;
	if (!level && t->bar) {
		RECT b = menu_rect(t->w);
		HDC dc = dc_get(t->w, NULL, DCX_WINDOW | DCX_CACHE | DCX_CLIPSIBLINGS);
		if (dc) { menu_bar_paint(t->w, dc, &b); dc_release(dc); }
	} else if (m->wnd) InvalidateRect(m->wnd, NULL, FALSE);
}
static void tell_select(struct track *t, struct menu *m, int k)
{
	if (t->f & TPM_NONOTIFY) return;
	const struct item *i = m && k >= 0 && k < m->n ? &m->it[k] : NULL;
	if (!i) return;
	UINT f = i->state | (i->type & MFT_SEPARATOR) | (i->type & MFT_OWNERDRAW) | (i->bmp && !i->text ? MF_BITMAP : 0) | (i->sub ? MF_POPUP : 0) | (m->system ? MF_SYSMENU : 0) | (t->keys ? 0 : MF_MOUSESELECT) | MF_HILITE;
	SendMessageW(t->h, WM_MENUSELECT, MAKEWPARAM(i->sub ? (UINT)k : i->id, f), (LPARAM)m->h);
}

/* closes everything above `level` */
static void close_to(struct track *t, int level)
{
	while (t->n > level) {
		struct menu *m = menu_get(t->open[--t->n]);
		if (!m) continue;
		m->focus = -1;
		HWND p = m->wnd;
		m->wnd = NULL;
		if (p) {
			DestroyWindow(p);
			if (!(t->f & TPM_NONOTIFY)) SendMessageW(t->h, WM_UNINITMENUPOPUP, (WPARAM)t->open[t->n], m->system ? MAKELPARAM(0, MF_SYSMENU) : 0);
		}
	}
}

static void focus_on(struct track *t, int level, int k)
{
	struct menu *m = menu_get(t->open[level]);
	if (!m || m->focus == k) return;
	if (t->n > level + 1) close_to(t, level + 1);
	m->focus = k;
	again(t, level);
	/* a list longer than the screen moves along */
	struct wnd *w = level || !t->bar ? wnd_peek(m->wnd) : NULL;
	if (w && k >= 0 && m->cy > rc_h(&w->r)) {
		int off = (int)GetWindowLongPtrW(w->h, 16), h = rc_h(&w->r), e = scale(16), o = off;
		if (m->it[k].r.top - off < e) off = m->it[k].r.top - e;
		if (m->it[k].r.bottom - off > h - e) off = m->it[k].r.bottom - h + e;
		off = max(0, min(off, m->cy - h));
		if (off != o) { SetWindowLongPtrW(w->h, 16, off); InvalidateRect(w->h, NULL, FALSE); }
	}
	tell_select(t, m, k);
}

/* shows a popup. excl: rectangle it shall not cover (screen), for menus below another one or under the bar */
static BOOL show_popup(struct track *t, HMENU h, int x, int y, const RECT *excl, BOOL below, int index)
{
	struct menu *m = menu_get(h);
	if (!m || t->n == COUNT(t->open)) return FALSE;
	if (!(t->f & TPM_NONOTIFY)) {
		if (m->system) { struct wnd *o = wnd_peek(m->owner); if (o) system_menu_states(o); }
		SendMessageW(t->h, WM_INITMENUPOPUP, (WPARAM)h, MAKELPARAM(index, m->system));
	}
	m = menu_get(h);
	if (!m || !wnd_peek(t->h)) return FALSE;
	changed(m);
	popup_layout(m, t->h);
	MONITORINFO mi = { .cbSize = sizeof mi };
	POINT p = { x, y };
	GetMonitorInfoW(MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST), &mi);
	RECT s = mi.rcMonitor;
	int cx = m->cx, cy = min(m->cy, m->maxh ? (int)m->maxh : m->cy);
	cy = min(cy, rc_h(&s));
	if (!excl || !t->n) {
		if (t->f & TPM_CENTERALIGN && !t->n) x -= cx / 2; else if (t->f & TPM_RIGHTALIGN && !t->n) x -= cx;
		if (t->f & TPM_VCENTERALIGN && !t->n) y -= cy / 2; else if (t->f & TPM_BOTTOMALIGN && !t->n) y -= cy;
	}
	if (x + cx > s.right) x = excl && !below ? excl->left - cx + scale(3) : max(s.right - cx, s.left);
	if (y + cy > s.bottom) y = excl && below && excl->top - cy >= s.top ? excl->top - cy : (!excl && y - cy >= s.top ? y - cy : max(s.bottom - cy, s.top));
	if (x < s.left) x = s.left;
	if (y < s.top) y = s.top;
	m->focus = -1;
	HWND wnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, MAKEINTRESOURCEW(32768), NULL, WS_POPUP, x, y, cx, cy, t->h, NULL, user_module, h);
	if (!wnd) return FALSE;
	SetWindowLongPtrW(wnd, 8, (LONG_PTR)t->h);
	m->wnd = wnd;
	t->open[t->n++] = h;
	ShowWindow(wnd, SW_SHOWNA);
	UpdateWindow(wnd);
	event_notify(EVENT_SYSTEM_MENUPOPUPSTART, wnd, OBJID_CLIENT, 0);
	return TRUE;
}
static void open_sub(struct track *t, int level, BOOL first)
{
	struct menu *m = menu_get(t->open[level]);
	if (!m || m->focus < 0 || m->focus >= m->n) return;
	struct item *i = &m->it[m->focus];
	int at = m->focus;
	if (!i->sub || i->state & (MF_GRAYED | MF_DISABLED)) return;
	if (t->n > level + 1) { if (t->open[level + 1] == i->sub) return; close_to(t, level + 1); }
	POINT o = origin(t, level);
	RECT r = rc_move(i->r, o.x, o.y);
	HMENU h = i->sub;
	if (!level && t->bar) show_popup(t, h, r.left, r.bottom, &r, TRUE, at); else show_popup(t, h, r.right - scale(3), r.top - EDGE - scale(2), &r, FALSE, at);
	m = menu_get(h);
	if (!first || !m || t->n != level + 2) return;
	for (int k = 0; k < m->n; k++) if (!(m->it[k].type & MFT_SEPARATOR)) { focus_on(t, level + 1, k); break; }
}

/* the menu and line under a point. -1 = none */
static int level_at(struct track *t, POINT p, int *line)
{
	*line = -1;
	for (int l = t->n - 1; l >= 0; l--) {
		const struct menu *m = menu_get(t->open[l]);
		if (!m) continue;
		POINT o = origin(t, l), q = { p.x - o.x, p.y - o.y };
		if (!l && t->bar) {
			RECT b = menu_rect(t->w);
			if (q.x < 0 || q.y < 0 || q.x >= rc_w(&b) || q.y >= rc_h(&b)) continue;
		} else {
			const struct wnd *w = wnd_peek(m->wnd);
			if (!w || !rc_has(&w->r, p)) continue;
		}
		for (int k = 0; k < m->n; k++) if (rc_has(&m->it[k].r, q)) { *line = k; break; }
		return l;
	}
	return -1;
}

static void choose(struct track *t, int level)
{
	struct menu *m = menu_get(t->open[level]);
	if (!m || m->focus < 0 || m->focus >= m->n) return;
	const struct item *i = &m->it[m->focus];
	if (i->type & MFT_SEPARATOR || i->state & (MF_GRAYED | MF_DISABLED)) return;
	if (i->sub) { open_sub(t, level, t->keys); return; }
	t->cmd = i->id;
	t->from = m->h;
	t->at = m->focus;
	t->done = t->end = TRUE;
}

static void step(struct track *t, int level, int d)
{
	struct menu *m = menu_get(t->open[level]);
	if (!m || !m->n) return;
	int k = m->focus;
	for (int n = 0; n < m->n; n++) {
		k = k < 0 ? (d > 0 ? 0 : m->n - 1) : (k + d + m->n) % m->n;
		if (!(m->it[k].type & MFT_SEPARATOR)) { focus_on(t, level, k); return; }
	}
}

static WCHAR up(WCHAR c) { return (WCHAR)(ULONG_PTR)CharUpperW((LPWSTR)(ULONG_PTR)c); }
static WCHAR letter_of(const WCHAR *s)
{
	for (; s && *s; s++) if (*s == '&') { if (s[1] == '&') s++; else return up(s[1]); }
	return 0;
}
static BOOL key_char(struct track *t, WCHAR c)
{
	int l = t->n - 1, hits = 0, first = -1, next = -1;
	struct menu *m = menu_get(t->open[l]);
	if (!m) return FALSE;
	c = up(c);
	for (int pass = 0; pass < 2 && !hits; pass++) for (int k = 0; k < m->n; k++) {
		const struct item *i = &m->it[k];
		if (!i->text || i->type & (MFT_SEPARATOR | MFT_OWNERDRAW)) continue;
		/* without any mark the first letter counts */
		WCHAR x = letter_of(i->text);
		if (pass ? x || up(i->text[0]) != c : x != c) continue;
		hits++;
		if (first < 0) first = k;
		if (next < 0 && k > m->focus) next = k;
	}
	if (hits == 1) { focus_on(t, l, first); t->keys = TRUE; choose(t, l); return TRUE; }
	if (hits) { focus_on(t, l, next >= 0 ? next : first); return TRUE; }
	LRESULT r = SendMessageW(t->h, WM_MENUCHAR, MAKEWPARAM(c, m->system ? MF_SYSMENU : l || !t->bar ? MF_POPUP : 0), (LPARAM)m->h);
	switch (HIWORD(r)) {
	case MNC_CLOSE: t->end = TRUE; return TRUE;
	case MNC_EXECUTE: focus_on(t, l, LOWORD(r)); choose(t, l); return TRUE;
	case MNC_SELECT: focus_on(t, l, LOWORD(r)); return TRUE;
	}
	MessageBeep(0);
	return FALSE;
}

/* from one entry of the bar to the next; the system menu stands in front of the first */
static void bar_step(struct track *t, int d)
{
	struct menu *m = menu_get(t->open[0]);
	BOOL was = t->n > 1;
	if (!t->bar || !m || !m->n) return;
	step(t, 0, d);
	if (was) open_sub(t, 0, TRUE);
}

static void key(struct track *t, UINT vk)
{
	int l = t->n - 1;
	struct menu *m = menu_get(t->open[l]);
	BOOL inbar = !l && t->bar;
	if (!m) { t->end = TRUE; return; }
	t->keys = TRUE;
	switch (vk) {
	case VK_ESCAPE: if (l && (t->bar || l > 0)) close_to(t, l); else t->end = TRUE; if (!t->end && l == 1 && t->bar) again(t, 0); break;
	case VK_MENU: case VK_F10: t->end = TRUE; break;
	case VK_UP: if (inbar) open_sub(t, 0, TRUE); else step(t, l, -1); break;
	case VK_DOWN: if (inbar) open_sub(t, 0, TRUE); else step(t, l, 1); break;
	case VK_HOME: m->focus = -1; step(t, l, 1); break;
	case VK_END: m->focus = -1; step(t, l, -1); break;
	case VK_RETURN: case VK_SPACE: if (m->focus >= 0) choose(t, l); else t->end = vk == VK_RETURN; break;
	case VK_RIGHT:
		if (!inbar && m->focus >= 0 && m->focus < m->n && m->it[m->focus].sub && !(m->it[m->focus].state & (MF_GRAYED | MF_DISABLED))) open_sub(t, l, TRUE);
		else if (t->bar) { if (l > 1) close_to(t, 2); bar_step(t, 1); }
		break;
	case VK_LEFT:
		if (l > 1 || (l == 1 && !t->bar)) close_to(t, l);
		else if (t->bar) bar_step(t, -1);
		break;
	}
}

#define SUBTIMER 0xfffd

static void track(struct track *t, BOOL down)
{
	struct queue *q = t->w->q;
	struct track *before = current;
	POINT seen = pointer_now;
	MSG m;
	current = t;
	q->popups++;
	q->in->menu = t->w;
	set_capture(t->w, 1);
	/* the button that opened it may still be held: letting it go over a line chooses that */
	BOOL held = down, moved = FALSE;
	while (!t->end && wnd_peek(t->h)) {
		if (q->in->capture != t->w) break;
		if (!peek(&m, NULL, 0, 0, PM_REMOVE)) { if (!(t->f & TPM_NONOTIFY)) { SendMessageW(t->h, WM_ENTERIDLE, MSGF_MENU, (LPARAM)(t->n && menu_get(t->open[t->n - 1]) ? menu_get(t->open[t->n - 1])->wnd : NULL)); if (t->end || !wnd_peek(t->h)) break; } msg_loop_wait(); continue; }
		if (m.message == WM_QUIT) { PostQuitMessage((int)m.wParam); break; }
		if (hook_any(WH_MSGFILTER) && hook_call(WH_MSGFILTER, MSGF_MENU, 0, (LPARAM)&m, FALSE)) continue;
		if (m.message == WM_SYSTIMER && m.wParam == SUBTIMER) {
			timer_kill(t->h, SUBTIMER, TRUE);
			int line, l = level_at(t, pointer_now, &line);
			const struct menu *k = l >= 0 ? menu_get(t->open[l]) : NULL;
			if (k && k->focus == line && line >= 0) { t->keys = FALSE; if (k->it[line].sub) open_sub(t, l, FALSE); else if (t->n > l + 1) close_to(t, l + 1); }
			continue;
		}
		if (m.message == WM_KEYDOWN || m.message == WM_SYSKEYDOWN) {
			if (m.wParam != VK_SPACE && ((m.wParam >= 'A' && m.wParam <= 'Z') || (m.wParam >= '0' && m.wParam <= '9') || m.wParam >= VK_OEM_1 || (m.wParam >= VK_NUMPAD0 && m.wParam <= VK_DIVIDE))) { m.message = WM_KEYDOWN; TranslateMessage(&m); } else key(t, (UINT)m.wParam);
			continue;
		}
		if (m.message == WM_KEYUP || m.message == WM_SYSKEYUP) continue;
		if (m.message == WM_CHAR || m.message == WM_SYSCHAR) { key_char(t, (WCHAR)m.wParam); continue; }
		if ((m.message >= WM_MOUSEFIRST && m.message <= WM_MOUSELAST) || (m.message >= WM_NCMOUSEMOVE && m.message <= WM_NCXBUTTONDBLCLK)) {
			int line, l = level_at(t, m.pt, &line);
			struct menu *k = l >= 0 ? menu_get(t->open[l]) : NULL;
			BOOL nosep = k && line >= 0 && !(k->it[line].type & MFT_SEPARATOR);
			switch (m.message) {
			case WM_MOUSEMOVE:
				if (m.pt.x == seen.x && m.pt.y == seen.y) break;
				seen = m.pt;
				moved = TRUE;
				if (!k) { struct menu *top = menu_get(t->open[t->n - 1]); if (top && top->focus >= 0 && t->n > (t->bar ? 1 : 0) && !(t->bar && t->n == 1)) focus_on(t, t->n - 1, -1); break; }
				if (!nosep) { if (l == t->n - 1 && !(t->bar && !l)) focus_on(t, l, -1); break; }
				if (k->focus == line && (t->n <= l + 1 || t->open[l + 1] == k->it[line].sub)) break;
				t->keys = FALSE;
				if (!l && t->bar) { BOOL was = t->n > 1; focus_on(t, 0, line); if (was || held) open_sub(t, 0, FALSE); break; }
				if (k->focus != line) { struct menu *p = k; int o = p->focus; p->focus = line; again(t, l); if (o != line) tell_select(t, p, line); }
				timer_set(t->h, SUBTIMER, 200, NULL, TRUE);
				break;
			case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK: case WM_NCLBUTTONDOWN: case WM_NCRBUTTONDOWN:
				if (!k) {
					/* beside every menu: it ends, and the click goes to where it was made */
					t->end = TRUE;
					struct hw *e = mem_get(sizeof *e);
					struct wnd *u = wnd_from_point(desktop, m.pt, FALSE);
					u = u ? top_of(u) : NULL;
					if (e && u && !(t->bar && u == t->w && 0)) {
						*e = (struct hw){ .kind = HW_BUTTON, .top = u->h, .time = m.time, .pt = m.pt, .a = m.message == WM_RBUTTONDOWN || m.message == WM_RBUTTONDBLCLK || m.message == WM_NCRBUTTONDOWN ? 2 : 1, .b = 1, .llseen = TRUE };
						e->next = q->hw;
						user_lock();
						if (!q->hw) q->hwend = &e->next;
						q->hw = e;
						user_unlock();
					} else mem_put(e);
					break;
				}
				held = TRUE;
				if (!nosep) break;
				t->keys = FALSE;
				if (!l && t->bar && t->n > 1 && k->focus == line) { t->end = TRUE; break; }     /* the open entry of the bar again: closed */
				focus_on(t, l, line);
				if (k->it[line].sub) open_sub(t, l, FALSE);
				break;
			case WM_LBUTTONUP: case WM_RBUTTONUP: case WM_NCLBUTTONUP: case WM_NCRBUTTONUP:
				if (m.message == WM_RBUTTONUP && !(t->f & TPM_RIGHTBUTTON) && !(held && t->bar)) { if (nosep && !(t->f & TPM_NONOTIFY)) SendMessageW(t->h, WM_MENURBUTTONUP, (WPARAM)line, (LPARAM)k->h); break; }
				if (!held && !k) break;
				if (held && !moved && down) { held = down = FALSE; break; }     /* the click that opened it */
				held = FALSE;
				if (!k || !nosep) { if (!k && moved && down) t->end = TRUE; down = FALSE; break; }
				down = FALSE;
				t->keys = FALSE;
				if (k->focus != line) focus_on(t, l, line);
				if (k->it[line].sub) { if (t->n <= l + 1) open_sub(t, l, FALSE); } else choose(t, l);
				break;
			case WM_MOUSEWHEEL: {
				struct menu *top = menu_get(t->open[t->n - 1]);
				struct wnd *pw = top ? wnd_peek(top->wnd) : NULL;
				if (pw && top->cy > rc_h(&pw->r)) { int off = (int)GetWindowLongPtrW(pw->h, 16) - (SHORT)HIWORD(m.wParam) * scale(20) * 3 / 120; SetWindowLongPtrW(pw->h, 16, max(0, min(off, top->cy - rc_h(&pw->r)))); InvalidateRect(pw->h, NULL, FALSE); }
				break;
			}
			}
			continue;
		}
		TranslateMessage(&m);
		DispatchMessageW(&m);
	}
	timer_kill(t->h, SUBTIMER, TRUE);
	close_to(t, t->bar ? 1 : 0);
	current = before;
	q->popups--;
	if (wnd_peek(t->h)) {
		if (t->bar) { struct menu *b = menu_get(t->open[0]); if (b) { b->focus = -1; again(t, 0); } }
		q->in->menu = NULL;
		if (q->in->capture == t->w) set_capture(NULL, 0);
		if (wnd_peek(t->h) && !(t->f & TPM_NONOTIFY)) SendMessageW(t->h, WM_MENUSELECT, MAKEWPARAM(0, 0xffff), 0);
	}
	q->in->altalone = FALSE;
}

static void result(struct track *t, BOOL sys)
{
	if (!t->done || !wnd_peek(t->h)) return;
	const struct menu *m = menu_get(t->from);
	if (sys) PostMessageW(t->h, WM_SYSCOMMAND, t->cmd, t->keys ? 0 : MAKELPARAM(pointer_now.x, pointer_now.y));
	else if (m && menu_get(t->open[0]) && menu_get(t->open[0])->style & MNS_NOTIFYBYPOS) PostMessageW(t->h, WM_MENUCOMMAND, (WPARAM)t->at, (LPARAM)t->from);
	else PostMessageW(t->h, WM_COMMAND, MAKEWPARAM(t->cmd, 0), 0);
}

/* the bar of a window: a click on it, or Alt and a letter */
void menu_bar_track(struct wnd *w, POINT p, BOOL keyboard, WCHAR c)
{
	struct track t = { .w = w, .h = w->h, .f = TPM_LEFTBUTTON | TPM_RIGHTBUTTON };
	struct menu *m = w->style & WS_CHILD || w->hidemenu ? NULL : menu_get(w->menu);
	HWND h = w->h;
	RECT r = wnd_screen(w), b = menu_rect(w), mb = rc_move(b, r.left, r.top);
	BOOL sys = keyboard ? c == ' ' || !m : !rc_has(&mb, p);
	if (w->q->popups || (sys && !(w->style & WS_SYSMENU)) || w->style & WS_DISABLED) return;
	if (keyboard && !m && c && c != ' ') { MessageBeep(0); return; }
	if (hook_any(WH_CBT) && 0) return;
	SetCursor(LoadCursorW(NULL, (LPCWSTR)IDC_ARROW));
	send(w, WM_ENTERMENULOOP, FALSE, 0);
	if (!wnd_peek(h)) return;
	event_notify(EVENT_SYSTEM_MENUSTART, h, sys ? OBJID_SYSMENU : OBJID_MENU, 0);
	HMENU menu = sys ? system_menu(w, FALSE) : w->menu;
	send(w, WM_INITMENU, (WPARAM)menu, 0);
	if (!wnd_peek(h)) return;
	if (sys) {
		RECT cap = has_frame(w) ? (RECT){ w->top->frame.left, w->top->frame.top, w->top->frame.left, w->top->frame.top } : caption_rect(w);
		set_capture(w, 1);
		show_popup(&t, menu, r.left + cap.left, r.top + cap.bottom, NULL, TRUE, 0);
		if (keyboard && t.n) step(&t, 0, 1);
		track(&t, !keyboard);
	} else if ((m = menu_get(w->menu)) && m->n) {
		int line;
		t.bar = TRUE;
		t.keys = keyboard;
		t.open[t.n++] = w->menu;
		set_capture(w, 1);
		if (keyboard) { if (!c) step(&t, 0, 1); else if (!key_char(&t, c)) t.end = TRUE; }
		else if (level_at(&t, p, &line) == 0 && line >= 0) { focus_on(&t, 0, line); open_sub(&t, 0, FALSE); }
		track(&t, !keyboard);
	}
	if (!wnd_peek(h)) return;
	event_notify(EVENT_SYSTEM_MENUEND, h, sys ? OBJID_SYSMENU : OBJID_MENU, 0);
	send(w, WM_EXITMENULOOP, FALSE, 0);
	result(&t, sys);
}

EXPORT WINBOOL WINAPI TrackPopupMenuEx(HMENU h, UINT f, int x, int y, HWND owner, LPTPMPARAMS ex)
{
	struct menu *m = menu_want(h);
	struct wnd *w = wnd_get(owner);
	if (!m || !w) return FALSE;
	if (w->q->tid != GetCurrentThreadId()) return fail(ERROR_ACCESS_DENIED);
	if (w->q->popups && !(f & TPM_RECURSE)) return fail(ERROR_POPUP_ALREADY_ACTIVE);
	if (!m->n) return TRUE;
	struct track t = { .w = w, .h = owner, .f = f };
	SetCursor(LoadCursorW(NULL, (LPCWSTR)IDC_ARROW));
	if (!(f & TPM_NONOTIFY)) { SendMessageW(owner, WM_ENTERMENULOOP, TRUE, 0); SendMessageW(owner, WM_INITMENU, (WPARAM)h, 0); if (!wnd_peek(owner)) return FALSE; }
	set_capture(w, 1);
	RECT e;
	if (ex) e = ex->rcExclude;
	if (!show_popup(&t, h, x, y, ex ? &e : NULL, (f & TPM_VERTICAL) != 0, 0)) { set_capture(NULL, 0); return FALSE; }
	track(&t, (keys_now[VK_LBUTTON] | keys_now[VK_RBUTTON]) & 0x80 ? TRUE : FALSE);
	if (wnd_peek(owner) && !(f & TPM_NONOTIFY)) SendMessageW(owner, WM_EXITMENULOOP, TRUE, 0);
	if (f & TPM_RETURNCMD) return t.done ? (WINBOOL)t.cmd : 0;
	if (!(f & TPM_NONOTIFY)) { m = menu_get(h); result(&t, m && m->system); }
	return TRUE;
}
EXPORT WINBOOL WINAPI TrackPopupMenu(HMENU h, UINT f, int x, int y, int r, HWND owner, const RECT *rc) { UNUSED(r); UNUSED(rc); return TrackPopupMenuEx(h, f, x, y, owner, NULL); }
EXPORT WINBOOL WINAPI EndMenu(void)
{
	struct track *t = current;
	if (!t) return FALSE;
	t->end = TRUE;
	PostMessageW(t->h, WM_NULL, 0, 0);
	return TRUE;
}
EXPORT WINBOOL WINAPI CalculatePopupWindowPosition(const POINT *a, const SIZE *z, UINT f, RECT *excl, RECT *o)
{
	if (!a || !z || !o) return FALSE;
	MONITORINFO mi = { .cbSize = sizeof mi };
	GetMonitorInfoW(MonitorFromPoint(*a, MONITOR_DEFAULTTONEAREST), &mi);
	RECT s = f & TPM_WORKAREA ? mi.rcWork : mi.rcMonitor;
	int x = a->x, y = a->y;
	if (f & TPM_CENTERALIGN) x -= z->cx / 2; else if (f & TPM_RIGHTALIGN) x -= z->cx;
	if (f & TPM_VCENTERALIGN) y -= z->cy / 2; else if (f & TPM_BOTTOMALIGN) y -= z->cy;
	if (y + z->cy > s.bottom) y = excl && excl->top - z->cy >= s.top ? excl->top - z->cy : s.bottom - z->cy;
	if (y < s.top) y = excl && excl->bottom + z->cy <= s.bottom ? excl->bottom : s.top;
	x = max(s.left, min(x, s.right - z->cx));
	*o = (RECT){ x, y, x + z->cx, y + z->cy };
	return TRUE;
}

/* a window goes: its menu loop ends */
void menu_window_gone(struct wnd *w)
{
	for (struct track *t = current; t; t = NULL) if (t->w == w) t->end = TRUE;
}
/* an accelerator is about to give a command: the program can enable or disable the line first */
static int popup_holding(struct menu *m, UINT cmd, HMENU *in)
{
	for (int i = 0; i < m->n; i++) {
		if (!m->it[i].sub) { if (m->it[i].id == cmd) { *in = m->h; return i; } continue; }
		struct menu *s = menu_get(m->it[i].sub);
		if (s && popup_holding(s, cmd, in) >= 0) return i;
	}
	return -1;
}
void menu_tell_popups(struct wnd *w, HMENU h, UINT cmd)
{
	struct menu *m = menu_get(h);
	HMENU in = NULL;
	int at = m ? popup_holding(m, cmd, &in) : -1;
	if (at >= 0 && in != h) SendMessageW(w->h, WM_INITMENUPOPUP, (WPARAM)in, MAKELPARAM(at, 0));
}

/* ---- where things are --------------------------------------------------------------------------------------------------------------------------------------- */

EXPORT WINBOOL WINAPI HiliteMenuItem(HWND h, HMENU menu, UINT at, UINT f)
{
	struct menu *m = menu_want(menu);
	struct item *i = m ? item_of(&m, at, f) : NULL;
	struct wnd *w = wnd_get(h);
	if (!i || !w) return FALSE;
	i->state = (i->state & ~(UINT)MFS_HILITE) | (f & MF_HILITE);
	redraw_frame(w);
	return TRUE;
}
EXPORT WINBOOL WINAPI GetMenuItemRect(HWND h, HMENU menu, UINT at, LPRECT o)
{
	struct menu *m = menu_want(menu);
	struct wnd *w = h ? wnd_get(h) : NULL;
	if (!m || at >= (UINT)m->n || !o) return FALSE;
	POINT p = { 0, 0 };
	if (w && w->menu == menu && !(w->style & WS_CHILD)) { RECT r = wnd_screen(w), b = menu_rect(w); bar_layout(w, m, rc_w(&b)); p = (POINT){ r.left + b.left, r.top + b.top }; }
	else { struct wnd *k = wnd_peek(m->wnd); if (!k) return FALSE; p = (POINT){ k->r.left, k->r.top }; }
	*o = rc_move(m->it[at].r, p.x, p.y);
	return TRUE;
}
EXPORT int WINAPI MenuItemFromPoint(HWND h, HMENU menu, POINT p)
{
	struct menu *m = menu_want(menu);
	for (int i = 0; m && i < m->n; i++) { RECT r; if (GetMenuItemRect(h, menu, (UINT)i, &r) && rc_has(&r, p)) return i; }
	return -1;
}
EXPORT WINBOOL WINAPI GetMenuBarInfo(HWND h, LONG obj, LONG at, PMENUBARINFO o)
{
	struct wnd *w = wnd_get(h);
	if (!w || !o || o->cbSize != sizeof *o) return FALSE;
	HMENU mh = obj == OBJID_MENU ? w->menu : obj == OBJID_SYSMENU ? w->sysmenu : (HMENU)GetWindowLongPtrW(h, 0);
	struct menu *m = menu_get(mh);
	*o = (MENUBARINFO){ .cbSize = sizeof *o };
	if (!m) return FALSE;
	o->hMenu = mh;
	if (obj == OBJID_MENU) { RECT r = wnd_screen(w), b = menu_rect(w); o->rcBar = rc_move(b, r.left, r.top); } else if (m->wnd) GetWindowRect(m->wnd, &o->rcBar);
	if (at > 0 && at <= m->n) { GetMenuItemRect(h, mh, (UINT)at - 1, &o->rcBar); if (m->it[at - 1].sub) { struct menu *s = menu_get(m->it[at - 1].sub); o->hwndMenu = s ? s->wnd : NULL; } }
	o->fBarFocused = current && current->open[0] == mh;
	o->fFocused = at > 0 && m->focus == at - 1;
	return TRUE;
}
