/* SPDX-License-Identifier: EUPL-1.2 */
/* mdi.c: windows inside a window, with one of them active and a list of them in the menu (MDI) */
#include "user.h"
#include "names.h"

struct mdi {
	HWND active;
	HMENU window;                           /* the menu that lists the children */
	UINT first;                             /* number of the first child */
	int made;                               /* how many were made: where the next one goes */
	BOOL maxed;                             /* the active one fills the client */
	WCHAR *title;                           /* of the frame without the name of the child */
};
#define LISTED 9                                /* so many are listed, then "More windows" */

static LRESULT CALLBACK client_proc(HWND, UINT, WPARAM, LPARAM);
static struct mdi *mdi_of(HWND h) { struct wnd *w = wnd_peek(h); return w && w->ctl && w->cls->proc == client_proc ? w->ctl : NULL; }
static BOOL is_doc(HWND h) { return h && !GetWindow(h, GW_OWNER) && GetWindowLongW(h, GWL_EXSTYLE) & WS_EX_MDICHILD; }

static void title(HWND client)
{
	struct mdi *m = mdi_of(client);
	HWND f = GetParent(client);
	WCHAR t[256], s[600];
	if (!m) return;
	if (!m->title) { if (!GetWindowTextW(f, t, COUNT(t))) *t = 0; m->title = wcs_dup(t); }
	wcs_copy(s, m->title ? m->title : L"", 256);
	if (m->maxed && m->active && GetWindowTextW(m->active, t, COUNT(t))) { wcscat(s, L" - ["); wcscat(s, t); wcscat(s, L"]"); }
	DefWindowProcW(f, WM_SETTEXT, 0, (LPARAM)s);
}

/* the children at the end of the "Window" menu */
static void menu_list(HWND client)
{
	struct mdi *m = mdi_of(client);
	if (!m || !m->window) return;
	int n = GetMenuItemCount(m->window), k = n;
	while (k > 0) { UINT id = GetMenuItemID(m->window, k - 1); if (id == (UINT)-1 || id < m->first || id > m->first + LISTED) break; k--; }
	if (k < n && k > 0 && GetMenuState(m->window, (UINT)k - 1, MF_BYPOSITION) & MF_SEPARATOR) k--;
	while (n > k) DeleteMenu(m->window, (UINT)--n, MF_BYPOSITION);
	int c = 0;
	for (UINT id = m->first; ; id++) {
		HWND h = GetDlgItem(client, (int)id);
		if (!h) break;
		if (!is_doc(h) || !(GetWindowLongW(h, GWL_STYLE) & WS_VISIBLE)) continue;
		WCHAR s[300], t[256];
		if (!c) AppendMenuW(m->window, MF_SEPARATOR, 0, NULL);
		if (c == LISTED) { AppendMenuW(m->window, MF_STRING, m->first + LISTED, L"&More Windows..."); break; }
		if (!GetWindowTextW(h, t, COUNT(t))) *t = 0;
		s[0] = '&'; s[1] = (WCHAR)('1' + c); s[2] = ' ';
		wcs_copy(s + 3, t, 256);
		AppendMenuW(m->window, MF_STRING | (h == m->active ? MF_CHECKED : 0), id, s);
		c++;
	}
}

static void activate(HWND client, HWND h)
{
	struct mdi *m = mdi_of(client);
	HWND was = m->active;
	if (was == h) return;
	if (h && (!wnd_peek(h) || GetWindowLongW(h, GWL_STYLE) & WS_DISABLED)) return;
	BOOL frame = GetForegroundWindow() == GetAncestor(client, GA_ROOT);
	m->active = h;
	if (was && wnd_peek(was)) { SendMessageW(was, WM_NCACTIVATE, FALSE, 0); SendMessageW(was, WM_MDIACTIVATE, (WPARAM)was, (LPARAM)h); }
	if (!h) { menu_list(client); title(client); return; }
	SetWindowPos(h, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
	if (m->maxed && !IsZoomed(h)) ShowWindow(h, SW_SHOWMAXIMIZED);
	if (m->maxed && was && was != h && wnd_peek(was) && IsZoomed(was)) ShowWindow(was, SW_SHOWNOACTIVATE);
	SendMessageW(h, WM_NCACTIVATE, frame, 0);
	SendMessageW(h, WM_MDIACTIVATE, (WPARAM)was, (LPARAM)h);
	if (frame && wnd_peek(h)) SetFocus(client);
	menu_list(client);
	title(client);
}

static HWND neighbour(HWND client, HWND h, BOOL back)
{
	HWND first = GetWindow(h, back ? GW_HWNDLAST : GW_HWNDFIRST), k = h;
	for (int i = 0; i < 4096; i++) {
		k = GetWindow(k, back ? GW_HWNDPREV : GW_HWNDNEXT);
		if (!k) k = first;
		if (k == h || !k) return NULL;
		if (is_doc(k) && (GetWindowLongW(k, GWL_STYLE) & (WS_VISIBLE | WS_DISABLED)) == WS_VISIBLE) return k;
	}
	UNUSED(client);
	return NULL;
}

static void fit_client(HWND client)
{
	/* a maximized child fills the client whatever its size */
	struct mdi *m = mdi_of(client);
	RECT c;
	if (!m || !m->active || !IsZoomed(m->active)) return;
	GetClientRect(client, &c);
	AdjustWindowRectEx(&c, (DWORD)GetWindowLongW(m->active, GWL_STYLE), FALSE, (DWORD)GetWindowLongW(m->active, GWL_EXSTYLE));
	SetWindowPos(m->active, NULL, c.left, c.top, c.right - c.left, c.bottom - c.top, SWP_NOZORDER | SWP_NOACTIVATE);
}

static HWND make(HWND client, struct mdi *m, const MDICREATESTRUCTW *s, DWORD ex)
{
	UINT id = m->first;
	RECT c;
	while (GetDlgItem(client, (int)id)) id++;
	GetClientRect(client, &c);
	int step = metric(SM_CYCAPTION) + metric(SM_CYSIZEFRAME), at = m->made++ % 8 * step;
	DWORD style = s->style | WS_CHILD | WS_CLIPSIBLINGS;
	int x = s->x, y = s->y, cx = s->cx, cy = s->cy;
	if (!(GetWindowLongW(client, GWL_STYLE) & MDIS_ALLCHILDSTYLES)) style = (style & (WS_CHILD | WS_CLIPSIBLINGS | WS_MINIMIZE | WS_MAXIMIZE | WS_HSCROLL | WS_VSCROLL | WS_CLIPCHILDREN)) | WS_VISIBLE | WS_OVERLAPPEDWINDOW;
	if (x == CW_USEDEFAULT || x == (short)0x8000) { x = at; y = at; }
	if (cx == CW_USEDEFAULT || cx == (short)0x8000 || !cx) cx = c.right * 3 / 4;
	if (cy == CW_USEDEFAULT || cy == (short)0x8000 || !cy) cy = c.bottom * 3 / 4;
	if (m->maxed) style |= WS_MAXIMIZE;
	return CreateWindowExW(WS_EX_MDICHILD | ex, s->szClass, s->szTitle, style, x, y, cx, cy, client, (HMENU)(ULONG_PTR)id, s->hOwner, (void *)s);
}

static LRESULT CALLBACK client_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
	struct wnd *w = wnd_peek(h);
	struct mdi *m = w ? w->ctl : NULL;
	if (!m && msg != WM_NCCREATE) return DefWindowProcW(h, msg, wp, lp);
	switch (msg) {
	case WM_NCCREATE: {
		const CLIENTCREATESTRUCT *c = ((const CREATESTRUCTW *)lp)->lpCreateParams;
		m = mem_get(sizeof *m);
		if (!m) return FALSE;
		w->ctl = m;
		w->style |= WS_CLIPCHILDREN;
		if (c) { m->window = c->hWindowMenu; m->first = c->idFirstChild; }
		return DefWindowProcW(h, msg, wp, lp);
	}
	case WM_NCDESTROY: w->ctl = NULL; mem_put(m->title); mem_put(m); return 0;
	case WM_SIZE: fit_client(h); return 0;
	case WM_SETFOCUS: if (m->active && !IsIconic(m->active)) SetFocus(m->active); return 0;
	case WM_MDICREATE: return (LRESULT)make(h, m, (const MDICREATESTRUCTW *)lp, 0);
	case WM_MDIGETACTIVE: if (lp) *(BOOL *)lp = m->active && IsZoomed(m->active); return (LRESULT)m->active;
	case WM_MDIACTIVATE: activate(h, (HWND)wp); return 0;
	case WM_MDINEXT: { HWND k = (HWND)wp ? (HWND)wp : m->active; if (k && (k = neighbour(h, k, lp != 0))) { if (!lp && m->active) SetWindowPos(m->active, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE); activate(h, k); } return 0; }
	case WM_MDIDESTROY: {
		HWND k = (HWND)wp;
		if (!is_doc(k)) return 0;
		if (k == m->active) { HWND n = neighbour(h, k, FALSE); BOOL was = m->maxed; if (n) activate(h, n); else { m->active = NULL; m->maxed = FALSE; } UNUSED(was); }
		/* the numbers have no gaps */
		int id = GetDlgCtrlID(k);
		DestroyWindow(k);
		for (HWND n; (n = GetDlgItem(h, ++id)); ) SetWindowLongPtrW(n, GWLP_ID, id - 1);
		menu_list(h);
		title(h);
		return 0;
	}
	case WM_MDIRESTORE: ShowWindow((HWND)wp, SW_SHOWNORMAL); return 0;
	case WM_MDIMAXIMIZE: ShowWindow((HWND)wp, SW_SHOWMAXIMIZED); return 0;
	case WM_MDICASCADE: CascadeWindows(h, (UINT)wp, NULL, 0, NULL); return TRUE;
	case WM_MDITILE: TileWindows(h, (UINT)wp, NULL, 0, NULL); return TRUE;
	case WM_MDIICONARRANGE: ArrangeIconicWindows(h); return 0;
	case WM_MDISETMENU: {
		HWND f = GetParent(h);
		HMENU o = GetMenu(f);
		if (lp && (HMENU)lp != m->window) { HMENU k = m->window; m->window = NULL; UNUSED(k); m->window = (HMENU)lp; }
		if (wp) SetMenu(f, (HMENU)wp);
		menu_list(h);
		return (LRESULT)o;
	}
	case WM_MDIREFRESHMENU: menu_list(h); return (LRESULT)GetMenu(GetParent(h));
	case WM_PARENTNOTIFY: if (LOWORD(wp) == WM_LBUTTONDOWN || LOWORD(wp) == WM_RBUTTONDOWN) { POINT p = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) }; HWND k = ChildWindowFromPoint(h, p); if (k && k != h && is_doc(k)) activate(h, k); } return 0;
	}
	return DefWindowProcW(h, msg, wp, lp);
}

static LRESULT frame_proc(HWND h, HWND client, UINT msg, WPARAM wp, LPARAM lp, BOOL ansi)
{
	struct mdi *m = client ? mdi_of(client) : NULL;
	if (m) switch (msg) {
	case WM_COMMAND: {
		UINT id = LOWORD(wp);
		if (lp || id < m->first || !m->first) {
			/* what the system menu of a maximized child sends */
			if ((id & 0xfff0) >= SC_SIZE && (id & 0xffff) >= 0xf000 && m->active && IsZoomed(m->active)) return SendMessageW(m->active, WM_SYSCOMMAND, wp, lp);
			break;
		}
		HWND k = GetDlgItem(client, (int)id);
		if (k && is_doc(k)) { if (IsIconic(k)) ShowWindow(k, SW_RESTORE); activate(client, k); return 0; }
		break;
	}
	case WM_NCACTIVATE: if (m->active) SendMessageW(m->active, WM_NCACTIVATE, wp, lp); break;
	case WM_SETTEXT: {
		mem_put(m->title);
		m->title = ansi ? wide_of(CP_ACP, (const char *)lp, -1) : wcs_dup((const WCHAR *)lp);
		title(client);
		return 1;
	}
	case WM_SETFOCUS: SetFocus(client); return 0;
	case WM_SIZE: MoveWindow(client, 0, 0, LOWORD(lp), HIWORD(lp), TRUE); return 0;
	case WM_NEXTMENU: break;
	}
	return ansi ? DefWindowProcA(h, msg, wp, lp) : DefWindowProcW(h, msg, wp, lp);
}
EXPORT LRESULT WINAPI DefFrameProcW(HWND h, HWND c, UINT m, WPARAM w, LPARAM l) { return frame_proc(h, c, m, w, l, FALSE); }
EXPORT LRESULT WINAPI DefFrameProcA(HWND h, HWND c, UINT m, WPARAM w, LPARAM l) { return frame_proc(h, c, m, w, l, TRUE); }

static LRESULT child_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp, BOOL ansi)
{
	HWND client = GetParent(h);
	struct mdi *m = mdi_of(client);
	if (m) switch (msg) {
	case WM_SETTEXT: { LRESULT r = ansi ? DefWindowProcA(h, msg, wp, lp) : DefWindowProcW(h, msg, wp, lp); menu_list(client); title(client); return r; }
	case WM_CLOSE: SendMessageW(client, WM_MDIDESTROY, (WPARAM)h, 0); return 0;
	case WM_CHILDACTIVATE: if (GetWindowLongW(h, GWL_STYLE) & WS_VISIBLE) activate(client, h); return 0;
	case WM_MOUSEACTIVATE: activate(client, h); break;
	case WM_SETFOCUS: if (m->active != h) activate(client, h); break;
	case WM_SHOWWINDOW: if (wp && !lp && m->active != h) { LRESULT r = ansi ? DefWindowProcA(h, msg, wp, lp) : DefWindowProcW(h, msg, wp, lp); PostMessageW(client, WM_MDIACTIVATE, (WPARAM)h, 0); return r; } break;
	case WM_SIZE:
		if (h == m->active || !m->active) {
			BOOL z = wp == SIZE_MAXIMIZED;
			if (wp != SIZE_MINIMIZED && z != m->maxed) { m->maxed = z; title(client); DrawMenuBar(GetParent(client)); }
		}
		break;
	case WM_GETMINMAXINFO: {
		MINMAXINFO *i = (MINMAXINFO *)lp;
		RECT c;
		GetClientRect(client, &c);
		AdjustWindowRectEx(&c, (DWORD)GetWindowLongW(h, GWL_STYLE), FALSE, (DWORD)GetWindowLongW(h, GWL_EXSTYLE));
		i->ptMaxPosition = (POINT){ c.left, c.top };
		i->ptMaxSize = (POINT){ c.right - c.left, c.bottom - c.top };
		return 0;
	}
	case WM_SYSCOMMAND:
		switch (wp & 0xfff0) {
		case SC_NEXTWINDOW: SendMessageW(client, WM_MDINEXT, (WPARAM)h, 0); return 0;
		case SC_PREVWINDOW: SendMessageW(client, WM_MDINEXT, (WPARAM)h, 1); return 0;
		}
		break;
	case WM_MENUCHAR: PostMessageW(GetParent(client), WM_SYSCOMMAND, SC_KEYMENU, LOWORD(wp)); return MAKELRESULT(0, MNC_CLOSE);
	}
	return ansi ? DefWindowProcA(h, msg, wp, lp) : DefWindowProcW(h, msg, wp, lp);
}
EXPORT LRESULT WINAPI DefMDIChildProcW(HWND h, UINT m, WPARAM w, LPARAM l) { return child_proc(h, m, w, l, FALSE); }
EXPORT LRESULT WINAPI DefMDIChildProcA(HWND h, UINT m, WPARAM w, LPARAM l) { return child_proc(h, m, w, l, TRUE); }

EXPORT HWND WINAPI CreateMDIWindowW(LPCWSTR cls, LPCWSTR name, DWORD style, int x, int y, int cx, int cy, HWND parent, HINSTANCE inst, LPARAM param)
{
	MDICREATESTRUCTW s = { cls, name, inst, x, y, cx, cy, style, param };
	return (HWND)SendMessageW(parent, WM_MDICREATE, 0, (LPARAM)&s);
}
EXPORT HWND WINAPI CreateMDIWindowA(LPCSTR cls, LPCSTR name, DWORD style, int x, int y, int cx, int cy, HWND parent, HINSTANCE inst, LPARAM param)
{
	AUTOFREE WCHAR *c = IS_INTRESOURCE(cls) ? NULL : wide_of(CP_ACP, cls, -1), *n = name ? wide_of(CP_ACP, name, -1) : NULL;
	return CreateMDIWindowW(c ? c : (LPCWSTR)cls, n, style, x, y, cx, cy, parent, inst, param);
}

EXPORT WINBOOL WINAPI TranslateMDISysAccel(HWND client, LPMSG m)
{
	struct mdi *d = mdi_of(client);
	if (!d || !m || m->message != WM_KEYDOWN || !d->active || GetKeyState(VK_CONTROL) >= 0 || GetKeyState(VK_MENU) < 0) return FALSE;
	WPARAM c = m->wParam == VK_F4 ? SC_CLOSE : m->wParam == VK_F6 || m->wParam == VK_TAB ? GetKeyState(VK_SHIFT) < 0 ? SC_PREVWINDOW : SC_NEXTWINDOW : 0;
	if (!c) return FALSE;
	SendMessageW(d->active, WM_SYSCOMMAND, c, (LPARAM)m->wParam);
	return TRUE;
}

void mdi_register(void) { class_system(L"MDIClient", 0, client_proc, sizeof(void *), (HCURSOR)(ULONG_PTR)32512, (HBRUSH)(COLOR_APPWORKSPACE + 1)); }
