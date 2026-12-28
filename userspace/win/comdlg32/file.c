/* SPDX-License-Identifier: EUPL-1.2 */
/* file.c: the window in which files are chosen */
#include "dlg.h"

struct entry { WCHAR *name; BOOL dir; ULONGLONG size; FILETIME t; int pic; };
static const WCHAR key[] = L"Ranix.FileDialog";
enum { ID_UP = 0x5001, ID_MAKE, ID_CUSTOM = 0x5100 };

static BOOL is_dir(const WCHAR *p) { DWORD a = GetFileAttributesW(p); return a != INVALID_FILE_ATTRIBUTES && a & FILE_ATTRIBUTE_DIRECTORY; }
/* the name in a path, after the last backslash or slash; and its ending, with the dot */
static WCHAR *leaf_of(const WCHAR *p) { const WCHAR *l = p; for (; *p; p++) if (*p == '\\' || *p == '/') l = p + 1; return (WCHAR *)l; }
static BOOL full_of(const WCHAR *p, WCHAR *o, DWORD n) { DWORD k = GetFullPathNameW(p, n, o, NULL); return k && k < n; }
/* FALSE: it does not fit */
static BOOL join(WCHAR *o, SIZE_T n, const WCHAR *a, const WCHAR *b) { SIZE_T k = wcslen(a); wcs_copy(o, a, n); if (k && a[k - 1] != '\\' && k + 1 < n) { o[k++] = '\\'; o[k] = 0; } if (k + wcslen(b) >= n) { *o = 0; return FALSE; } wcs_copy(o + k, b, n - k); return TRUE; }
static BOOL whole(const WCHAR *p) { return p[0] == '\\' || p[0] == '/' || (p[0] && p[1] == ':'); }
static BOOL fits(const WCHAR *n, const WCHAR *s, const WCHAR *e)
{
	const WCHAR *star = NULL, *back = NULL;
	if (e - s == 3 && s[0] == '*' && s[1] == '.' && s[2] == '*') return TRUE;
	for (;;) {
		if (s < e && *s == '*') { star = ++s; back = n; continue; }
		if (!*n && s == e) return TRUE;
		if (*n && s < e && (*s == '?' || towupper(*s) == towupper(*n))) { s++; n++; continue; }
		if (!star || !*back) return FALSE;
		s = star; n = ++back;
	}
}
static BOOL wanted(const struct ask *a, const WCHAR *n)
{
	const WCHAR *s = *a->wild ? a->wild : a->type >= 1 && a->type <= a->ntype ? a->spec[a->type - 1] : L"*";
	while (*s) { while (*s == ' ' || *s == ';') s++; const WCHAR *e = s; while (*e && *e != ';') e++; const WCHAR *z = e; while (z > s && z[-1] == ' ') z--; if (z > s && fits(n, s, z)) return TRUE; s = e; }
	return FALSE;
}

/* ---- pictures: folder, file, drive ------------------------------------------------------------------------------------------------ */

static HIMAGELIST pictures(void)
{
	int k = GetSystemMetrics(SM_CXSMICON);
	HIMAGELIST l = ImageList_Create(k, k, ILC_COLOR32 | ILC_MASK, 3, 1);
	HDC s = GetDC(NULL), dc = CreateCompatibleDC(s);
	HBITMAP b = CreateCompatibleBitmap(s, k * 3, k);
	HGDIOBJ o = SelectObject(dc, b);
	#define BOX(x0, y0, x1, y1, c) do { RECT q = { at + (x0) * k / 16, (y0) * k / 16, at + (x1) * k / 16, (y1) * k / 16 }; SetBkColor(dc, c); ExtTextOutW(dc, 0, 0, ETO_OPAQUE, &q, NULL, 0, NULL); } while (0)
	int at = 0;
	BOX(0, 0, 48, 16, RGB(255, 0, 255));
	BOX(1, 3, 7, 5, RGB(214, 158, 46)); BOX(1, 5, 15, 14, RGB(214, 158, 46)); BOX(2, 6, 14, 13, RGB(255, 214, 112));
	at = k;
	BOX(3, 1, 13, 15, RGB(140, 140, 140)); BOX(4, 2, 12, 14, RGB(255, 255, 255)); for (int y = 4; y < 13; y += 2) BOX(5, y, 11, y + 1, RGB(170, 190, 215));
	at = 2 * k;
	BOX(1, 5, 15, 12, RGB(110, 110, 110)); BOX(2, 6, 14, 11, RGB(205, 205, 205)); BOX(11, 8, 13, 9, RGB(40, 170, 60));
	SelectObject(dc, o);
	DeleteDC(dc);
	ReleaseDC(NULL, s);
	ImageList_AddMasked(l, b, RGB(255, 0, 255));
	DeleteObject(b);
	return l;
}

/* ---- what is in a folder ------------------------------------------------------------------------------------------------------------ */

static void forget(struct ask *a) { for (int i = 0; i < a->ne; i++) mem_put(a->e[i].name); mem_put(a->e); a->e = NULL; a->ne = 0; }
static struct entry *more(struct ask *a, const WCHAR *n)
{
	if (!(a->ne & 63)) { void *g = mem_grow(a->e, (SIZE_T)(a->ne + 64) * sizeof *a->e); if (!g) return NULL; a->e = g; }
	a->e[a->ne] = (struct entry){ .name = wcs_dup(n) };
	return &a->e[a->ne++];
}
static int CALLBACK order(LPARAM x, LPARAM y, LPARAM p)
{
	const struct ask *a = (struct ask *)p;
	const struct entry *e = &a->e[x], *f = &a->e[y];
	int r = 0;
	if (e->dir != f->dir) return e->dir ? -1 : 1;
	if (a->sort == 1) r = CompareFileTime(&e->t, &f->t);
	else if (a->sort == 2) { const WCHAR *g = wcsrchr(e->name, '.'), *h = wcsrchr(f->name, '.'); r = lstrcmpiW(g ? g : L"", h ? h : L""); }
	else if (a->sort == 3) r = e->size < f->size ? -1 : e->size > f->size;
	if (!r) r = lstrcmpiW(e->name, f->name);
	return a->down ? -r : r;
}
static void show(struct ask *a)
{
	WCHAR p[1100], b[128];
	forget(a);
	SendMessageW(a->list, WM_SETREDRAW, FALSE, 0);
	ListView_DeleteAllItems(a->list);
	if (!*a->folder) {
		DWORD m = GetLogicalDrives();
		for (int i = 0; i < 26; i++) if (m >> i & 1) { WCHAR d[4] = { (WCHAR)('A' + i), ':', '\\', 0 }; struct entry *e = more(a, d); if (e) { e->dir = TRUE; e->pic = 2; } }
	} else {
		WIN32_FIND_DATAW f;
		join(p, COUNT(p), a->folder, L"*");
		HANDLE h = FindFirstFileW(p, &f);
		if (h != INVALID_HANDLE_VALUE) {
			do {
				BOOL d = (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
				if (!wcscmp(f.cFileName, L".") || !wcscmp(f.cFileName, L"..") || (f.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN && !(a->opt & FOS_FORCESHOWHIDDEN))) continue;
				if (!d && (a->opt & FOS_PICKFOLDERS || !wanted(a, f.cFileName))) continue;
				struct entry *e = more(a, f.cFileName);
				if (!e) break;
				e->dir = d; e->pic = !d; e->t = f.ftLastWriteTime; e->size = (ULONGLONG)f.nFileSizeHigh << 32 | f.nFileSizeLow;
			} while (FindNextFileW(h, &f));
			FindClose(h);
		}
	}
	for (int i = 0; i < a->ne; i++) {
		const struct entry *e = &a->e[i];
		LVITEMW it = { .mask = LVIF_TEXT | LVIF_IMAGE | LVIF_PARAM, .iItem = i, .pszText = e->name, .iImage = e->pic, .lParam = i };
		int k = (int)SendMessageW(a->list, LVM_INSERTITEMW, 0, (LPARAM)&it);
		it = (LVITEMW){ .iSubItem = 1, .pszText = b };
		SYSTEMTIME s;
		FILETIME l;
		if (e->pic != 2 && FileTimeToLocalFileTime(&e->t, &l) && FileTimeToSystemTime(&l, &s)) { wsprintfW(b, L"%02d.%02d.%04d %02d:%02d", s.wDay, s.wMonth, s.wYear, s.wHour, s.wMinute); SendMessageW(a->list, LVM_SETITEMTEXTW, (WPARAM)k, (LPARAM)&it); }
		const WCHAR *x = wcsrchr(e->name, '.');
		it.iSubItem = 2;
		if (e->pic == 2) wcs_copy(b, L"Drive", COUNT(b)); else if (e->dir) wcs_copy(b, L"Folder", COUNT(b)); else if (x && x[1] && wcslen(x) < 40) { wcs_copy(b, x + 1, COUNT(b)); CharUpperW(b); wcscat(b, L" file"); } else wcs_copy(b, L"File", COUNT(b));
		SendMessageW(a->list, LVM_SETITEMTEXTW, (WPARAM)k, (LPARAM)&it);
		if (!e->dir) { it.iSubItem = 3; wsprintfW(b, L"%lu KB", (DWORD)min((e->size + 1023) / 1024, 0xffffffffull)); SendMessageW(a->list, LVM_SETITEMTEXTW, (WPARAM)k, (LPARAM)&it); }
	}
	ListView_SortItems(a->list, order, a);
	SendMessageW(a->list, WM_SETREDRAW, TRUE, 0);
	InvalidateRect(a->list, NULL, TRUE);
	SetWindowTextW(a->path, *a->folder ? a->folder : L"Computer");
	EnableWindow(a->up, *a->folder != 0);
	EnableWindow(a->make, *a->folder != 0);
}
BOOL ask_go(struct ask *a, const WCHAR *to)
{
	WCHAR b[FOLDER_MAX];
	if (*to) {
		if (!full_of(to, b, COUNT(b)) || !is_dir(b)) return FALSE;
		SIZE_T k = wcslen(b);
		if (k > 3 && b[k - 1] == '\\') b[k - 1] = 0;
	} else *b = 0;
	wcs_copy(a->folder, b, COUNT(a->folder));
	if (a->list) { show(a); if (a->told && a->live) a->told(a, T_FOLDER, 0, 0); }
	return TRUE;
}
static void go_up(struct ask *a)
{
	WCHAR b[FOLDER_MAX];
	wcs_copy(b, a->folder, COUNT(b));
	WCHAR *s = wcsrchr(b, '\\');
	if (!s || !s[1]) { ask_go(a, L""); return; }
	s[s == b + 2] = 0;
	ask_go(a, b);
}
static int chosen(const struct ask *a, int after) { int i = ListView_GetNextItem(a->list, after, LVNI_SELECTED); return i; }
static struct entry *entry_at(const struct ask *a, int i) { LVITEMW it = { .mask = LVIF_PARAM, .iItem = i }; return i >= 0 && SendMessageW(a->list, LVM_GETITEMW, 0, (LPARAM)&it) && it.lParam < a->ne ? &a->e[it.lParam] : NULL; }
void file_set(struct ask *a, const WCHAR *s) { WCHAR *n = s && *s ? wcs_dup(s) : NULL; mem_put(a->file); a->file = n; }
void ask_name(struct ask *a) { if (!a->ename) return; AUTOFREE WCHAR *b = text_of(a->ename); file_set(a, b); }

/* ---- taking what is written ------------------------------------------------------------------------------------------------------------- */

static void drop(struct ask *a) { for (int i = 0; i < a->nout; i++) mem_put(a->out[i]); mem_put(a->out); a->out = NULL; a->nout = 0; }
static BOOL take(struct ask *a, const WCHAR *p) { void *g = mem_grow(a->out, (SIZE_T)(a->nout + 1) * sizeof *a->out); if (!g) return FALSE; a->out = g; if (!(a->out[a->nout] = wcs_dup(p))) return FALSE; a->nout++; return TRUE; }
static void say(struct ask *a, const WCHAR *what, const WCHAR *more_, UINT f) { WCHAR b[1500], t[128]; GetWindowTextW(a->h, t, COUNT(t)); wcs_copy(b, what, 1100); wcscat(b, more_); MessageBoxW(a->h, b, t, MB_OK | f); }
/* the ending that a name without one gets: of the kind of file that is chosen, else what the program gave */
static BOOL ending(const struct ask *a, WCHAR *o, int n)
{
	if (a->type >= 1 && a->type <= a->ntype) { const WCHAR *s = a->spec[a->type - 1]; if (s[0] == '*' && s[1] == '.' && s[2]) { int k = 0; for (s += 2; *s && *s != ';' && *s != ' ' && k + 1 < n; s++) o[k++] = *s; o[k] = 0; if (!wcspbrk(o, L"*?")) return *o != 0; } }
	if (!a->ext || !*a->ext) return FALSE;
	wcs_copy(o, a->ext[0] == '.' ? a->ext + 1 : a->ext, (SIZE_T)n);
	return TRUE;
}
static void done(struct ask *a) { if (a->may && !a->may(a)) { if (IsWindow(a->h)) drop(a); return; } EndDialog(a->h, IDOK); }
static void accept(struct ask *a)
{
	static const WCHAR toolong[] = L"\nThe name is too long.";
	WCHAR p[LONG_PATH], full[LONG_PATH], x[64];
	AUTOFREE WCHAR *text = text_of(a->ename), *one = text ? wcs_dup(text) : NULL;
	WCHAR *s = text;
	drop(a);
	if (!one) return;
	while (*s == ' ') s++;
	for (SIZE_T k = wcslen(s); k && s[k - 1] == ' '; ) s[--k] = 0;
	if (a->opt & FOS_PICKFOLDERS) {
		if (!join(p, COUNT(p), *s && whole(s) ? L"" : a->folder, s)) { say(a, s, toolong, MB_ICONWARNING); return; }
		if (!*s) wcs_copy(p, a->folder, COUNT(p));
		if (!*p) return;
		if (!is_dir(p)) { say(a, p, L"\nThe folder was not found.", MB_ICONWARNING); return; }
		if (!full_of(p, full, COUNT(full))) { say(a, s, toolong, MB_ICONWARNING); return; }
		if (take(a, full)) done(a);
		return;
	}
	if (!*s) { const struct entry *e = entry_at(a, chosen(a, -1)); if (e && e->dir) { join(p, COUNT(p), a->folder, e->name); ask_go(a, p); } return; }
	if (wcspbrk(s, L"*?") && !wcschr(s, '\\') && wcslen(s) < COUNT(a->wild)) { wcs_copy(a->wild, s, COUNT(a->wild)); show(a); return; }
	/* several names stand in quotes */
	BOOL many = *s == '"';
	while (*s) {
		WCHAR *e = one;
		if (many) { while (*s && *s != '"') s++; if (!*s) break; s++; while (*s && *s != '"') *e++ = *s++; if (*s) s++; } else while (*s) *e++ = *s++;
		*e = 0;
		if (!*one) continue;
		if (!join(p, COUNT(p), whole(one) ? L"" : a->folder, one) || !full_of(p, full, COUNT(full))) { say(a, one, toolong, MB_ICONWARNING); drop(a); return; }
		if (is_dir(full)) { drop(a); if (ask_go(a, full)) SetWindowTextW(a->ename, L""); return; }
		const WCHAR *leaf = wcsrchr(full, '\\');
		if (!leaf || !leaf[1]) { say(a, one, L"\nThe path does not exist.\nCheck the path and try again.", MB_ICONWARNING); drop(a); return; }
		if (!wcschr(leaf, '.') && ending(a, x, COUNT(x)) && (a->save || GetFileAttributesW(full) == INVALID_FILE_ATTRIBUTES)) {
			SIZE_T k = wcslen(full);
			if (k + wcslen(x) + 2 > COUNT(full)) { say(a, one, toolong, MB_ICONWARNING); drop(a); return; }
			full[k] = '.';
			wcscpy(full + k + 1, x);
			if (!a->save && GetFileAttributesW(full) == INVALID_FILE_ATTRIBUTES) full[k] = 0;
		}
		if (full[wcslen(full) - 1] == '.') full[wcslen(full) - 1] = 0;
		leaf = wcsrchr(full, '\\');
		if (wcspbrk(leaf + 1, L"<>:\"/|?*")) { say(a, one, L"\nThe file name is not valid.", MB_ICONWARNING); drop(a); return; }
		BOOL there = GetFileAttributesW(full) != INVALID_FILE_ATTRIBUTES;
		if (!there && a->opt & (FOS_PATHMUSTEXIST | FOS_FILEMUSTEXIST)) {
			WCHAR d[LONG_PATH];
			wcs_copy(d, full, COUNT(d));
			d[leaf - full + (leaf - full <= 2)] = 0;
			if (!is_dir(d)) { say(a, d, L"\nThe path does not exist.\nCheck the path and try again.", MB_ICONWARNING); drop(a); return; }
		}
		if (!there && !a->save && a->opt & FOS_FILEMUSTEXIST) { say(a, leaf + 1, L"\nFile not found.\nCheck the file name and try again.", MB_ICONWARNING); drop(a); return; }
		if (!there && !a->save && a->opt & FOS_CREATEPROMPT) { WCHAR q[1400]; wcs_copy(q, leaf + 1, 1100); wcscat(q, L" does not exist.\nDo you want to create it?"); if (MessageBoxW(a->h, q, L"Open", MB_YESNO | MB_ICONQUESTION) != IDYES) { drop(a); return; } }
		if (there && a->save && a->opt & FOS_OVERWRITEPROMPT) { WCHAR q[1400]; wcs_copy(q, leaf + 1, 1100); wcscat(q, L" already exists.\nDo you want to replace it?"); if (MessageBoxW(a->h, q, L"Confirm Save As", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) { drop(a); return; } }
		if (there && a->save && a->opt & FOS_NOREADONLYRETURN && GetFileAttributesW(full) & FILE_ATTRIBUTE_READONLY) { say(a, leaf + 1, L"\nThe file is read-only.\nTry again with another name.", MB_ICONWARNING); drop(a); return; }
		if (a->nout && a->together && (wcslen(a->out[0]) < (SIZE_T)(leaf - full) || memcmp(a->out[0], full, (SIZE_T)(leaf + 1 - full) * sizeof(WCHAR)) || wcschr(a->out[0] + (leaf + 1 - full), '\\'))) { say(a, full, L"\nAll the files have to be in one folder.", MB_ICONWARNING); drop(a); return; }
		if (!take(a, full)) { drop(a); return; }
		if (!many || !(a->opt & FOS_ALLOWMULTISELECT)) break;
	}
	if (a->nout) done(a);
}
static void selected(struct ask *a)
{
	/* the names of what is marked, in the field: one as it is, several in quotes */
	BOOL dirs = (a->opt & FOS_PICKFOLDERS) != 0;
	SIZE_T k = 0, need = 1;
	int n = 0, i = -1;
	struct entry *e, *first = NULL;
	while ((i = chosen(a, i)) >= 0) if ((e = entry_at(a, i)) && e->dir == dirs) { n++; need += wcslen(e->name) + 3; if (!first) first = e; }
	if (!n) return;
	AUTOFREE WCHAR *b = mem_get(need * sizeof *b);
	if (!b) return;
	if (n == 1) wcscpy(b, first->name);
	else while ((i = chosen(a, i)) >= 0) if ((e = entry_at(a, i)) && e->dir == dirs) { if (k) b[k++] = ' '; b[k++] = '"'; wcscpy(b + k, e->name); k += wcslen(e->name); b[k++] = '"'; b[k] = 0; }
	SetWindowTextW(a->ename, b);
	if (a->told && a->live) a->told(a, T_SELECT, 0, 0);
}
static void type_changed(struct ask *a)
{
	WCHAR x[64];
	a->type = (int)SendMessageW(a->ctype, CB_GETCURSEL, 0, 0) + 1;
	*a->wild = 0;
	/* the name to be saved gets the ending of the kind */
	AUTOFREE WCHAR *b = text_of(a->ename), *n = b ? mem_get((wcslen(b) + COUNT(x)) * sizeof *n) : NULL;
	if (!n) return;
	wcscpy(n, b);
	WCHAR *d = wcsrchr(leaf_of(n), '.');
	const WCHAR *s = a->type <= a->ntype ? a->spec[a->type - 1] : L"";
	if (a->save && *b && d && s[0] == '*' && s[1] == '.' && s[2] != '*' && ending(a, x, COUNT(x))) { wcscpy(d + 1, x); SetWindowTextW(a->ename, n); }
	show(a);
	if (a->told && a->live) a->told(a, T_TYPE, 0, 0);
}

/* ---- the window ------------------------------------------------------------------------------------------------------------------------------ */

static void put(HWND h, int x, int y, int w, int hh) { if (h) SetWindowPos(h, NULL, x, y, w, hh, SWP_NOZORDER | SWP_NOACTIVATE); }
static int width_of(HWND h) { WCHAR b[256]; SIZE z = { 0, 0 }; HDC dc = GetDC(h); HGDIOBJ o = SelectObject(dc, dialog_font()); GetWindowTextW(h, b, COUNT(b)); GetTextExtentPoint32W(dc, b, (int)wcslen(b), &z); SelectObject(dc, o); ReleaseDC(h, dc); return z.cx; }
void ask_layout(struct ask *a)
{
	RECT c;
	if (!a->list) return;
	GetClientRect(a->h, &c);
	int m = px(10), bh = px(23), bw = px(84), y = c.bottom - m - bh, pw = px(130), lx = m + pw + px(8), lab = px(96), W = c.right;
	put(a->path, lx, m, W - lx - m - px(32) - px(100), bh);
	put(a->up, W - m - px(28) - px(100), m, px(28), bh);
	put(a->make, W - m - px(96), m, px(96), bh);
	put(a->bcancel, W - m - bw, y, bw, bh);
	put(a->bok, W - m - 2 * bw - px(8), y, bw, bh);
	/* what the program added: from the left, in lines as they fit */
	int x = m, right = W - m - 2 * bw - px(20), row = y;
	int need = 0, lines = 1;
	for (struct custom *k = a->custom; k; k = k->next) { if (k->gone || !k->h) continue; int w = k->kind == C_EDIT || k->kind == C_COMBO ? px(140) + (k->h2 ? width_of(k->h2) + px(6) : 0) : width_of(k->h) + px(28); if (need && need + w > right - m) { lines++; need = 0; } need += w + px(10); }
	row = y - (lines - 1) * (bh + px(6));
	int top = row;
	for (struct custom *k = a->custom; k; k = k->next) {
		if (!k->h) continue;
		ShowWindow(k->h, k->gone ? SW_HIDE : SW_SHOWNA);
		if (k->h2) ShowWindow(k->h2, k->gone ? SW_HIDE : SW_SHOWNA);
		if (k->gone) continue;
		int lw = k->h2 ? width_of(k->h2) + px(6) : 0, w = k->kind == C_EDIT || k->kind == C_COMBO ? px(140) + lw : width_of(k->h) + px(28);
		if (x > m && x + w > right) { x = m; row += bh + px(6); }
		if (k->h2) put(k->h2, x, row + px(4), lw, bh - px(4));
		put(k->h, x + lw, row, w - lw, k->kind == C_COMBO ? px(200) : bh);
		x += w + px(10);
	}
	y = min(top, y) - px(8) - bh;
	if (a->ctype) { put(a->ltype, m, y + px(4), lab, bh - px(4)); put(a->ctype, m + lab, y, W - 2 * m - lab, px(260)); y -= bh + px(6); }
	put(a->lname, m, y + px(4), lab, bh - px(4));
	put(a->ename, m + lab, y, W - 2 * m - lab, bh);
	int h = y - px(8) - (m + bh + px(8));
	put(a->places, m, m + bh + px(8), pw, h);
	put(a->list, lx, m + bh + px(8), W - lx - m, h);
	RedrawWindow(a->h, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
}
void custom_show(struct ask *a, struct custom *k)
{
	static const struct { const WCHAR *cls; DWORD st; } how[] = { [C_BUTTON] = { L"Button", WS_TABSTOP }, [C_CHECK] = { L"Button", WS_TABSTOP | BS_AUTOCHECKBOX }, [C_EDIT] = { L"Edit", WS_TABSTOP | ES_AUTOHSCROLL }, [C_COMBO] = { L"ComboBox", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST }, [C_RADIO] = { L"ComboBox", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST }, [C_TEXT] = { L"Static", SS_CENTERIMAGE }, [C_MENU] = { L"Button", WS_TABSTOP } };
	if (!a->h || k->h || k->kind >= C_SEPARATOR) { if (k->kind == C_GROUP && a->h && !k->h) k->h = add(a->h, L"Static", k->text, SS_CENTERIMAGE, -1, 0, 0, 0, 0); return; }
	k->h = add(a->h, how[k->kind].cls, k->kind == C_COMBO || k->kind == C_RADIO ? NULL : k->text, how[k->kind].st, ID_CUSTOM + (int)(k->id & 0xff), 0, 0, 0, 0);
	SetPropW(k->h, key, k);
	if (k->kind == C_CHECK) SendMessageW(k->h, BM_SETCHECK, k->checked, 0);
	if (k->kind == C_COMBO || k->kind == C_RADIO) { int i = 0; for (struct citem *t = k->items; t; t = t->next, i++) { SendMessageW(k->h, CB_ADDSTRING, 0, (LPARAM)t->text); if (t->id == k->chosen) SendMessageW(k->h, CB_SETCURSEL, (WPARAM)i, 0); } }
	if (k->dead) EnableWindow(k->h, FALSE);
}
static void place(struct ask *a, const WCHAR *name, int csidl)
{
	WCHAR *p = a->place[a->nplace];
	*p = 0;
	if (csidl >= 0 && (FAILED(SHGetFolderPathW(NULL, csidl, NULL, 0, p)) || !is_dir(p))) return;
	for (int i = 0; i < a->nplace; i++) if (!_wcsicmp(a->place[i], p)) return;
	LVITEMW it = { .mask = LVIF_TEXT | LVIF_IMAGE, .iItem = a->nplace++, .pszText = (WCHAR *)name, .iImage = csidl < 0 ? 2 : 0 };
	SendMessageW(a->places, LVM_INSERTITEMW, 0, (LPARAM)&it);
}
static void build(struct ask *a)
{
	HWND h = a->h;
	const WCHAR *ok = a->ok ? a->ok : a->opt & FOS_PICKFOLDERS ? L"&Select Folder" : a->save ? L"&Save" : L"&Open";
	SetWindowTextW(h, a->title ? a->title : a->opt & FOS_PICKFOLDERS ? L"Select Folder" : a->save ? L"Save As" : L"Open");
	/* the order is that of the Tab key: the name first */
	a->lname = add(h, L"Static", a->label ? a->label : a->opt & FOS_PICKFOLDERS ? L"&Folder:" : L"File &name:", 0, stc3, 0, 0, 0, 0);
	a->ename = add(h, L"Edit", a->file, WS_TABSTOP | ES_AUTOHSCROLL, edt1, 0, 0, 0, 0);
	if (a->ntype) {
		a->ltype = add(h, L"Static", a->save ? L"Save as &type:" : L"Files of &type:", 0, stc2, 0, 0, 0, 0);
		a->ctype = add(h, L"ComboBox", NULL, WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST, cmb1, 0, 0, 0, 0);
		for (int i = 0; i < a->ntype; i++) SendMessageW(a->ctype, CB_ADDSTRING, 0, (LPARAM)a->name[i]);
		if (a->type < 1 || a->type > a->ntype) a->type = 1;
		SendMessageW(a->ctype, CB_SETCURSEL, (WPARAM)(a->type - 1), 0);
	}
	for (struct custom *k = a->custom; k; k = k->next) custom_show(a, k);
	a->bok = add(h, L"Button", ok, WS_TABSTOP | BS_DEFPUSHBUTTON, IDOK, 0, 0, 0, 0);
	a->bcancel = add(h, L"Button", a->cancel ? a->cancel : L"Cancel", WS_TABSTOP, IDCANCEL, 0, 0, 0, 0);
	a->path = add(h, L"Edit", NULL, WS_TABSTOP | ES_AUTOHSCROLL, edt2, 0, 0, 0, 0);
	a->up = add(h, L"Button", L"\x2191", WS_TABSTOP, ID_UP, 0, 0, 0, 0);
	a->make = add(h, L"Button", L"New folder", WS_TABSTOP, ID_MAKE, 0, 0, 0, 0);
	a->places = add(h, WC_LISTVIEWW, NULL, WS_TABSTOP | LVS_REPORT | LVS_NOCOLUMNHEADER | LVS_SINGLESEL | LVS_SHOWSELALWAYS | LVS_SHAREIMAGELISTS, lst2, 0, 0, 0, 0);
	a->list = add(h, WC_LISTVIEWW, NULL, WS_TABSTOP | LVS_REPORT | LVS_SHOWSELALWAYS | LVS_SHAREIMAGELISTS | LVS_EDITLABELS | (a->opt & FOS_ALLOWMULTISELECT ? 0 : LVS_SINGLESEL), lst1, 0, 0, 0, 0);
	a->pics = pictures();
	for (int i = 0; i < 2; i++) { HWND l = i ? a->list : a->places; SendMessageW(l, LVM_SETIMAGELIST, LVSIL_SMALL, (LPARAM)a->pics); SendMessageW(l, LVM_SETEXTENDEDLISTVIEWSTYLE, 0, LVS_EX_FULLROWSELECT); }
	static const struct { const WCHAR *n; int w, f; } col[] = { { L"Name", 195, LVCFMT_LEFT }, { L"Date modified", 130, LVCFMT_LEFT }, { L"Type", 80, LVCFMT_LEFT }, { L"Size", 70, LVCFMT_RIGHT } };
	for (int i = 0; i < COUNT(col); i++) { LVCOLUMNW c = { .mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT, .fmt = col[i].f, .cx = px(col[i].w), .pszText = (WCHAR *)col[i].n }; SendMessageW(a->list, LVM_INSERTCOLUMNW, (WPARAM)i, (LPARAM)&c); }
	LVCOLUMNW c = { .mask = LVCF_WIDTH, .cx = px(122) };
	SendMessageW(a->places, LVM_INSERTCOLUMNW, 0, (LPARAM)&c);
	place(a, L"Desktop", CSIDL_DESKTOPDIRECTORY);
	place(a, L"Documents", CSIDL_PERSONAL);
	place(a, L"Pictures", CSIDL_MYPICTURES);
	place(a, L"Home", CSIDL_PROFILE);
	place(a, L"Computer", -1);
	WCHAR here[FOLDER_MAX];
	if (!*a->folder || !is_dir(a->folder)) { DWORD k = GetCurrentDirectoryW(COUNT(here), here); wcs_copy(a->folder, k && k < COUNT(here) ? here : L"", COUNT(a->folder)); }
	center(h, px(680), px(440));
	ask_layout(a);
	ask_go(a, a->folder);
	SetFocus(a->ename);
	/* without its ending the name is marked, ready to be typed over */
	const WCHAR *f = a->file ? a->file : L"", *d = wcsrchr(leaf_of(f), '.');
	SendMessageW(a->ename, EM_SETSEL, 0, a->save && d && d > f ? d - f : -1);
	a->live = TRUE;
	if (a->told) { a->told(a, T_START, 0, 0); a->told(a, T_FOLDER, 0, 0); }
}
static void make_folder(struct ask *a)
{
	WCHAR n[64] = L"New folder", p[LONG_PATH];
	for (int i = 2; i < 1000; i++) { join(p, COUNT(p), a->folder, n); if (GetFileAttributesW(p) == INVALID_FILE_ATTRIBUTES) break; wsprintfW(n, L"New folder (%d)", i); }
	if (!CreateDirectoryW(p, NULL)) { say(a, p, L"\nThe folder cannot be made.", MB_ICONWARNING); return; }
	show(a);
	for (int i = 0; i < a->ne; i++) { struct entry *e = entry_at(a, i); if (e && !wcscmp(e->name, n)) { SetFocus(a->list); ListView_SetItemState(a->list, i, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED); SendMessageW(a->list, LVM_ENSUREVISIBLE, (WPARAM)i, 0); SendMessageW(a->list, LVM_EDITLABELW, (WPARAM)i, 0); break; } }
}
static LRESULT notice(struct ask *a, const NMHDR *n)
{
	const NMLISTVIEW *l = (NMLISTVIEW *)n;
	WCHAR p[LONG_PATH], q[LONG_PATH];
	if (n->hwndFrom == a->places) { if (n->code == LVN_ITEMCHANGED && l->uNewState & LVIS_SELECTED && !(l->uOldState & LVIS_SELECTED) && a->live) ask_go(a, a->place[l->iItem]); return 0; }
	if (n->hwndFrom != a->list) return 0;
	switch (n->code) {
	case LVN_ITEMCHANGED: if ((l->uNewState ^ l->uOldState) & LVIS_SELECTED && a->live) selected(a); return 0;
	case LVN_COLUMNCLICK: a->down = a->sort == l->iSubItem && !a->down; a->sort = l->iSubItem; ListView_SortItems(a->list, order, a); return 0;
	case LVN_ITEMACTIVATE: { const struct entry *e = entry_at(a, ((NMITEMACTIVATE *)n)->iItem); if (!e) return 0; if (e->dir) { join(p, COUNT(p), a->folder, e->name); if (a->opt & FOS_PICKFOLDERS) SetWindowTextW(a->ename, L""); ask_go(a, p); } else accept(a); return 0; }
	case LVN_KEYDOWN: if (((NMLVKEYDOWN *)n)->wVKey == VK_BACK && *a->folder) go_up(a); else if (((NMLVKEYDOWN *)n)->wVKey == VK_F5) show(a); return 0;
	case LVN_BEGINLABELEDITW: { const struct entry *e = entry_at(a, ((NMLVDISPINFOW *)n)->item.iItem); return !e || e->pic == 2; }
	case LVN_ENDLABELEDITW: {
		const LVITEMW *i = &((NMLVDISPINFOW *)n)->item;
		struct entry *e = entry_at(a, i->iItem);
		if (!e || !i->pszText || !*i->pszText) return FALSE;
		if (!join(p, COUNT(p), a->folder, e->name) || !join(q, COUNT(q), a->folder, i->pszText)) { say(a, i->pszText, L"\nThe name is too long.", MB_ICONWARNING); return FALSE; }
		if (!MoveFileW(p, q)) { say(a, i->pszText, L"\nThe name cannot be changed.", MB_ICONWARNING); return FALSE; }
		mem_put(e->name);
		e->name = wcs_dup(i->pszText);
		return TRUE;
	}
	}
	return 0;
}
static INT_PTR CALLBACK proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	struct ask *a = m == WM_INITDIALOG ? (struct ask *)lp : (struct ask *)GetPropW(h, key);
	if (!a) return FALSE;
	switch (m) {
	case WM_INITDIALOG: a->h = h; SetPropW(h, key, a); build(a); return FALSE;
	case WM_SIZE: ask_layout(a); return TRUE;
	case WM_GETMINMAXINFO: ((MINMAXINFO *)lp)->ptMinTrackSize = (POINT){ px(480), px(320) }; return TRUE;
	case WM_NOTIFY: { LRESULT r = notice(a, (NMHDR *)lp); SetWindowLongPtrW(h, DWLP_MSGRESULT, r); return TRUE; }
	case WM_COMMAND: {
		int id = LOWORD(wp), c = HIWORD(wp);
		if (id == IDOK) {
			/* Enter in the path or in the list means that one */
			HWND f = GetFocus();
			WCHAR p[LONG_PATH];
			if (f == a->path) { AUTOFREE WCHAR *b = text_of(f); if (b && !ask_go(a, b)) say(a, b, L"\nThe path does not exist.\nCheck the path and try again.", MB_ICONWARNING); return TRUE; }
			if (f == a->list && (HWND)lp != a->bok) { const struct entry *e = entry_at(a, chosen(a, -1)); if (e && e->dir) { join(p, COUNT(p), a->folder, e->name); ask_go(a, p); return TRUE; } }
			accept(a);
			return TRUE;
		}
		if (id == IDCANCEL) { EndDialog(h, IDCANCEL); return TRUE; }
		if (id == ID_UP && c == BN_CLICKED) go_up(a);
		else if (id == ID_MAKE && c == BN_CLICKED) make_folder(a);
		else if (id == cmb1 && c == CBN_SELCHANGE) type_changed(a);
		else if (lp && id >= ID_CUSTOM) {
			struct custom *k = GetPropW((HWND)lp, key);
			if (!k) return TRUE;
			if (k->kind == C_CHECK && c == BN_CLICKED) { k->checked = SendMessageW(k->h, BM_GETCHECK, 0, 0) == BST_CHECKED; if (a->told) a->told(a, T_CHECK, k->id, (DWORD)k->checked); }
			else if ((k->kind == C_COMBO || k->kind == C_RADIO) && c == CBN_SELCHANGE) { int i = (int)SendMessageW(k->h, CB_GETCURSEL, 0, 0); struct citem *t = k->items; while (t && i-- > 0) t = t->next; if (t) { k->chosen = t->id; if (a->told) a->told(a, T_ITEM, k->id, t->id); } }
			else if (k->kind == C_EDIT && c == EN_CHANGE) { WCHAR *b = text_of(k->h); if (b) { mem_put(k->text); k->text = b; } }
			else if (k->kind == C_MENU && c == BN_CLICKED) { HMENU p = CreatePopupMenu(); RECT r; for (struct citem *t = k->items; t; t = t->next) AppendMenuW(p, MF_STRING, t->id, t->text); GetWindowRect(k->h, &r); UINT v = (UINT)TrackPopupMenu(p, TPM_RETURNCMD, r.left, r.bottom, 0, h, NULL); DestroyMenu(p); if (v && a->told) a->told(a, T_ITEM, k->id, v); }
			else if (k->kind == C_BUTTON && c == BN_CLICKED && a->told) a->told(a, T_PRESS, k->id, 0);
		}
		return TRUE;
	}
	case WM_DESTROY: ask_name(a); a->live = FALSE; a->h = a->list = a->ename = NULL; for (struct custom *k = a->custom; k; k = k->next) k->h = k->h2 = NULL; RemovePropW(h, key); return TRUE;
	}
	return FALSE;
}
BOOL ask_run(struct ask *a)
{
	last_error = 0;
	drop(a);
	/* a path in the name tells the folder */
	WCHAR *s = a->file ? wcsrchr(a->file, '\\') : NULL;
	if (s && whole(a->file) && s - a->file + 1 < FOLDER_MAX) { WCHAR d[FOLDER_MAX]; wcs_copy(d, a->file, (SIZE_T)(s - a->file) + 1 + (s - a->file <= 2)); if (is_dir(d)) { wcs_copy(a->folder, d, COUNT(a->folder)); memmove(a->file, s + 1, (wcslen(s + 1) + 1) * 2); } }
	INT_PTR r = run_dialog(a->owner, proc, a, WS_CLIPCHILDREN | WS_THICKFRAME | WS_MAXIMIZEBOX);
	forget(a);
	if (a->pics) ImageList_Destroy(a->pics);
	a->pics = NULL;
	a->ctype = a->ltype = a->lname = a->bok = a->bcancel = a->path = a->up = a->make = a->places = NULL;
	a->nplace = 0;
	if (r == -1) { last_error = CDERR_DIALOGFAILURE; return FALSE; }
	if (r != IDOK) { drop(a); return FALSE; }
	/* the folder of what was chosen becomes the current one, unless that is not wanted */
	if (!(a->opt & FOS_NOCHANGEDIR) && a->nout && *a->folder) SetCurrentDirectoryW(a->folder);
	return TRUE;
}
void ask_free(struct ask *a)
{
	drop(a);
	mem_put(a->file); mem_put(a->title); mem_put(a->ok); mem_put(a->cancel); mem_put(a->label); mem_put(a->ext);
	for (int i = 0; i < a->ntype; i++) { mem_put(a->name[i]); mem_put(a->spec[i]); }
	mem_put(a->name); mem_put(a->spec);
	for (struct custom *k = a->custom, *n; k; k = n) { n = k->next; for (struct citem *t = k->items, *u; t; t = u) { u = t->next; mem_put(t->text); mem_put(t); } mem_put(k->text); mem_put(k); }
	mem_put(a);
}

/* ---- GetOpenFileName and GetSaveFileName ------------------------------------------------------------------------------------------------------- */

static BOOL kinds(struct ask *a, const WCHAR *f)
{
	int n = 0;
	for (const WCHAR *s = f; s && *s; n++) { s += wcslen(s) + 1; if (!*s) break; s += wcslen(s) + 1; }
	if (!n) return TRUE;
	a->name = mem_get((SIZE_T)n * sizeof *a->name);
	a->spec = mem_get((SIZE_T)n * sizeof *a->spec);
	if (!a->name || !a->spec) return FALSE;
	for (; a->ntype < n; a->ntype++) { a->name[a->ntype] = wcs_dup(f); f += wcslen(f) + 1; a->spec[a->ntype] = wcs_dup(f); if (*f) f += wcslen(f) + 1; }
	return TRUE;
}
static BOOL choose(OPENFILENAMEW *o, BOOL save)
{
	if (!o || (o->lStructSize != sizeof *o && o->lStructSize != OPENFILENAME_SIZE_VERSION_400W)) { last_error = CDERR_STRUCTSIZE; return FALSE; }
	struct ask *a = mem_get(sizeof *a);
	if (!a) { last_error = CDERR_MEMALLOCFAILURE; return FALSE; }
	*a = (struct ask){ .owner = o->hwndOwner, .save = save, .together = TRUE, .type = (int)o->nFilterIndex };
	static const struct { DWORD o, f; } map[] = { { OFN_ALLOWMULTISELECT, FOS_ALLOWMULTISELECT }, { OFN_CREATEPROMPT, FOS_CREATEPROMPT }, { OFN_FILEMUSTEXIST, FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST }, { OFN_PATHMUSTEXIST, FOS_PATHMUSTEXIST }, { OFN_OVERWRITEPROMPT, FOS_OVERWRITEPROMPT }, { OFN_NOCHANGEDIR, FOS_NOCHANGEDIR }, { OFN_FORCESHOWHIDDEN, FOS_FORCESHOWHIDDEN }, { OFN_NOREADONLYRETURN, FOS_NOREADONLYRETURN } };
	for (int i = 0; i < COUNT(map); i++) if (o->Flags & map[i].o) a->opt |= map[i].f;
	if (o->lpstrTitle) a->title = wcs_dup(o->lpstrTitle);
	if (o->lpstrDefExt) a->ext = wcs_dup(o->lpstrDefExt);
	if (o->lpstrInitialDir && wcslen(o->lpstrInitialDir) < FOLDER_MAX) wcs_copy(a->folder, o->lpstrInitialDir, COUNT(a->folder));
	if (o->lpstrFile) file_set(a, o->lpstrFile);
	kinds(a, o->lpstrFilter);
	BOOL ok = ask_run(a);
	if (ok) {
		SIZE_T need = 0;
		BOOL many = a->nout > 1;
		const WCHAR *p = a->out[0], *leaf = wcsrchr(p, '\\') + 1;
		if (many) { need = (SIZE_T)(leaf - p) + 2; for (int i = 0; i < a->nout; i++) need += wcslen(wcsrchr(a->out[i], '\\') + 1) + 1; } else need = wcslen(p) + 1 + ((o->Flags & OFN_ALLOWMULTISELECT) != 0);
		if (o->lpstrFile && need > o->nMaxFile) { last_error = FNERR_BUFFERTOOSMALL; if (o->nMaxFile) o->lpstrFile[0] = (WCHAR)need; ok = FALSE; }
		else if (o->lpstrFile) {
			WCHAR *d = o->lpstrFile;
			o->nFileOffset = (WORD)(leaf - p);
			if (many) { SIZE_T k = (SIZE_T)(leaf - p) - (leaf - p > 3); memcpy(d, p, k * 2); d[k] = 0; o->nFileOffset = (WORD)(k + 1); d += k + 1; for (int i = 0; i < a->nout; i++) { const WCHAR *n = wcsrchr(a->out[i], '\\') + 1; wcscpy(d, n); d += wcslen(n) + 1; } *d = 0; }
			else { wcscpy(d, p); if (o->Flags & OFN_ALLOWMULTISELECT) d[wcslen(p) + 1] = 0; }
			const WCHAR *x = wcsrchr(leaf, '.');
			o->nFileExtension = !many && x ? (WORD)(x + 1 - p) : many ? 0 : (WORD)wcslen(p);
		}
		if (o->lpstrFileTitle && o->nMaxFileTitle) wcs_copy(o->lpstrFileTitle, leaf, o->nMaxFileTitle);
		o->nFilterIndex = (DWORD)a->type;
		o->Flags &= ~(DWORD)(OFN_READONLY | OFN_EXTENSIONDIFFERENT);
		if (o->lpstrDefExt && o->lpstrFile && ok && _wcsicmp(o->lpstrFile + o->nFileExtension, o->lpstrDefExt)) o->Flags |= OFN_EXTENSIONDIFFERENT;
	}
	ask_free(a);
	return ok;
}
EXPORT BOOL WINAPI GetOpenFileNameW(LPOPENFILENAMEW o) { return choose(o, FALSE); }
EXPORT BOOL WINAPI GetSaveFileNameW(LPOPENFILENAMEW o) { return choose(o, TRUE); }
static WCHAR *wide_list(const char *s) { int n = 0; if (!s) return NULL; while (s[n] || s[n + 1]) n++; n += 2; int k = MultiByteToWideChar(CP_ACP, 0, s, n, NULL, 0); WCHAR *w = mem_get((SIZE_T)k * 2); if (w) MultiByteToWideChar(CP_ACP, 0, s, n, w, k); return w; }
static BOOL choose_a(OPENFILENAMEA *o, BOOL save)
{
	if (!o || (o->lStructSize != sizeof *o && o->lStructSize != OPENFILENAME_SIZE_VERSION_400A)) { last_error = CDERR_STRUCTSIZE; return FALSE; }
	AUTOFREE WCHAR *filter = wide_list(o->lpstrFilter), *dir = wide_of(CP_ACP, o->lpstrInitialDir, -1), *title = wide_of(CP_ACP, o->lpstrTitle, -1), *ext = wide_of(CP_ACP, o->lpstrDefExt, -1), *in = wide_of(CP_ACP, o->lpstrFile, -1);
	SIZE_T n = max(o->nMaxFile, 2048u);
	AUTOFREE WCHAR *b = mem_get(n * 2);
	WCHAR leaf[MAX_PATH];
	OPENFILENAMEW w = { .lStructSize = sizeof w, .hwndOwner = o->hwndOwner, .hInstance = o->hInstance, .lpstrFilter = filter, .nFilterIndex = o->nFilterIndex, .lpstrFile = b, .nMaxFile = (DWORD)n, .lpstrFileTitle = leaf, .nMaxFileTitle = COUNT(leaf), .lpstrInitialDir = dir, .lpstrTitle = title, .Flags = o->Flags, .lpstrDefExt = ext };
	if (!b) { last_error = CDERR_MEMALLOCFAILURE; return FALSE; }
	wcs_copy(b, in ? in : L"", n);
	if (!choose(&w, save)) return FALSE;
	int k = 0;
	while (b[k] || (o->Flags & OFN_ALLOWMULTISELECT && b[k + 1])) k++;
	k += o->Flags & OFN_ALLOWMULTISELECT ? 2 : 1;
	int need = WideCharToMultiByte(CP_ACP, 0, b, k, NULL, 0, NULL, NULL);
	if (o->lpstrFile && (DWORD)need > o->nMaxFile) { last_error = FNERR_BUFFERTOOSMALL; if (o->nMaxFile > 1) *(WORD *)o->lpstrFile = (WORD)need; return FALSE; }
	if (o->lpstrFile) WideCharToMultiByte(CP_ACP, 0, b, k, o->lpstrFile, (int)o->nMaxFile, NULL, NULL);
	ansi_fit(o->lpstrFileTitle, (int)o->nMaxFileTitle, leaf);
	o->nFileOffset = (WORD)WideCharToMultiByte(CP_ACP, 0, b, w.nFileOffset, NULL, 0, NULL, NULL);
	o->nFileExtension = w.nFileExtension ? (WORD)WideCharToMultiByte(CP_ACP, 0, b, w.nFileExtension, NULL, 0, NULL, NULL) : 0;
	o->nFilterIndex = w.nFilterIndex;
	o->Flags = w.Flags;
	return TRUE;
}
EXPORT BOOL WINAPI GetOpenFileNameA(LPOPENFILENAMEA o) { return choose_a(o, FALSE); }
EXPORT BOOL WINAPI GetSaveFileNameA(LPOPENFILENAMEA o) { return choose_a(o, TRUE); }
