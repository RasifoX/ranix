/* SPDX-License-Identifier: EUPL-1.2 */
/* class.c: window classes */
#include "user.h"
#include "names.h"

static struct cls *classes;

static HINSTANCE module_of(HINSTANCE h) { return h ? h : GetModuleHandleW(NULL); }

/* a class name is a string or an atom */
static BOOL same_name(const struct cls *c, const WCHAR *name) { return IS_INTRESOURCE(name) ? c->atom == LOWORD(name) : c->name && !_wcsicmp(c->name, name); }

/* with the lock held: classes of the module first, then those for everybody, then our own */
struct cls *class_find(const WCHAR *name, HINSTANCE inst)
{
	struct cls *global = NULL;
	if (!name) return NULL;
	inst = module_of(inst);
	for (struct cls *c = classes; c; c = c->next) {
		if (c->gone || !same_name(c, name)) continue;
		if (!c->system && c->inst == inst) return c;
		if (!global && (c->system || c->style & CS_GLOBALCLASS)) global = c;
		else if (global && global->system && c->style & CS_GLOBALCLASS) global = c;
	}
	return global;
}

/* Nobody registered this name: the controls of comctl32 are there once it is loaded, and a
 * program may count on another DLL for that (on Windows shell32 brings it). TRUE: look again */
BOOL class_more(const WCHAR *name)
{
	static LONG done;
	if (IS_INTRESOURCE(name)) return FALSE;
	/* a second thread waits in the loader for the first, and looks again too: its first look may be old */
	if (!done) { LoadLibraryW(L"comctl32.dll"); InterlockedExchange(&done, 1); }
	return TRUE;
}

static void class_free(struct cls *c)
{
	for (struct cls **p = &classes; *p; p = &(*p)->next) if (*p == c) { *p = c->next; break; }
	if (c->dc) GdiRtxFreeDC(c->dc);
	mem_put(c->name);
	if (!IS_INTRESOURCE(c->menu)) { mem_put(c->menu); mem_put(c->menua); }
	mem_put(c->extra);
	mem_put(c);
}

/* numbers of the system's own classes */
static ATOM number_of(const WCHAR *s)
{
	int n = 0;
	if (*s != '#') return 0;
	for (s++; *s >= '0' && *s <= '9'; s++) n = n * 10 + *s - '0';
	return *s || n > 0xffff ? 0 : (ATOM)n;
}

static ATOM class_add(const WNDCLASSEXW *w, const char *menua, BOOL ansi, BOOL system)
{
	if (!w->lpszClassName || w->cbClsExtra < 0 || w->cbWndExtra < 0 || (!w->lpfnWndProc && !system)) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
	struct cls *c = mem_get(sizeof *c);
	if (!c) return 0;
	c->inst = module_of(w->hInstance);
	if (IS_INTRESOURCE(w->lpszClassName)) {
		c->atom = LOWORD(w->lpszClassName);
		c->name = wcs_dup(user_atom_name(c->atom));
	} else {
		if (wcslen(w->lpszClassName) > 255) { mem_put(c); SetLastError(ERROR_INVALID_PARAMETER); return 0; }
		c->name = wcs_dup(w->lpszClassName);
		c->atom = number_of(w->lpszClassName);
		if (!c->atom) c->atom = user_atom(w->lpszClassName, TRUE);
	}
	c->style = w->style;
	c->proc = proc_resolve(w->lpfnWndProc, &ansi);
	c->ansi = ansi;
	c->cbcls = w->cbClsExtra;
	c->cbwnd = w->cbWndExtra;
	c->icon = w->hIcon;
	c->iconsm = w->hIconSm;
	c->cursor = w->hCursor;
	c->brush = w->hbrBackground;
	if (IS_INTRESOURCE(w->lpszMenuName)) c->menu = (WCHAR *)w->lpszMenuName;
	else { c->menu = wcs_dup(w->lpszMenuName); c->menua = menua ? mem_raw(strlen(menua) + 1) : ansi_of(CP_ACP, c->menu, -1); if (menua && c->menua) strcpy(c->menua, menua); }
	c->system = system;
	if (c->cbcls) c->extra = mem_get(c->cbcls);
	user_lock();
	for (struct cls *o = classes; o; o = o->next)
		if (!o->gone && o->atom == c->atom && (system ? o->system : !o->system && (o->inst == c->inst || (o->style & c->style & CS_GLOBALCLASS)))) {
			user_unlock();
			c->next = NULL;
			mem_put(c->name); mem_put(c->extra);
			mem_put(c);
			SetLastError(ERROR_CLASS_ALREADY_EXISTS);
			return 0;
		}
	c->next = classes;
	classes = c;
	user_unlock();
	return c->atom;
}
ATOM class_system(const WCHAR *name, UINT style, WNDPROC proc, int extra, HCURSOR cur, HBRUSH brush)
{
	if (cur && IS_INTRESOURCE(cur)) cur = LoadCursorW(NULL, (LPCWSTR)cur);          /* a number: one of the system's */
	WNDCLASSEXW w = { .cbSize = sizeof w, .style = style, .lpfnWndProc = proc, .cbWndExtra = extra, .hCursor = cur, .hbrBackground = brush, .lpszClassName = name, .hInstance = user_module };
	return class_add(&w, NULL, FALSE, TRUE);
}

EXPORT ATOM WINAPI RegisterClassExW(const WNDCLASSEXW *w)
{
	if (!w || w->cbSize != sizeof *w) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
	return class_add(w, NULL, FALSE, FALSE);
}
EXPORT ATOM WINAPI RegisterClassExA(const WNDCLASSEXA *a)
{
	if (!a || a->cbSize != sizeof *a || !a->lpszClassName) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
	WNDCLASSEXW w;
	memcpy(&w, a, sizeof w);
	AUTOFREE WCHAR *name = IS_INTRESOURCE(a->lpszClassName) ? NULL : wide_of(CP_ACP, a->lpszClassName, -1), *menu = IS_INTRESOURCE(a->lpszMenuName) ? NULL : wide_of(CP_ACP, a->lpszMenuName, -1);
	if (name) w.lpszClassName = name;
	if (menu) w.lpszMenuName = menu;
	return class_add(&w, menu ? a->lpszMenuName : NULL, TRUE, FALSE);
}
EXPORT ATOM WINAPI RegisterClassW(const WNDCLASSW *c)
{
	if (!c) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
	WNDCLASSEXW w = { sizeof w, c->style, c->lpfnWndProc, c->cbClsExtra, c->cbWndExtra, c->hInstance, c->hIcon, c->hCursor, c->hbrBackground, c->lpszMenuName, c->lpszClassName, NULL };
	return RegisterClassExW(&w);
}
EXPORT ATOM WINAPI RegisterClassA(const WNDCLASSA *c)
{
	if (!c) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
	WNDCLASSEXA w = { sizeof w, c->style, c->lpfnWndProc, c->cbClsExtra, c->cbWndExtra, c->hInstance, c->hIcon, c->hCursor, c->hbrBackground, c->lpszMenuName, c->lpszClassName, NULL };
	return RegisterClassExA(&w);
}

EXPORT WINBOOL WINAPI UnregisterClassW(LPCWSTR name, HINSTANCE inst)
{
	user_lock();
	struct cls *c = class_find(name, inst);
	DWORD e = 0;
	if (!c || c->system) e = ERROR_CLASS_DOES_NOT_EXIST;
	else if (c->users) e = ERROR_CLASS_HAS_WINDOWS;
	else class_free(c);
	user_unlock();
	return e ? fail(e) : TRUE;
}
EXPORT WINBOOL WINAPI UnregisterClassA(LPCSTR name, HINSTANCE inst)
{
	AUTOFREE WCHAR *w = IS_INTRESOURCE(name) ? NULL : wide_of(CP_ACP, name, -1);
	return UnregisterClassW(w ? w : (LPCWSTR)name, inst);
}

EXPORT WINBOOL WINAPI GetClassInfoExW(HINSTANCE inst, LPCWSTR name, LPWNDCLASSEXW o)
{
	user_lock();
	struct cls *c = class_find(name, inst);
	if (!c) { user_unlock(); BOOL more = class_more(name); user_lock(); if (more) c = class_find(name, inst); }
	ATOM a = c ? c->atom : 0;
	if (c && o) {
		UINT cb = o->cbSize;
		*o = (WNDCLASSEXW){ cb, c->style, proc_handle(c->proc, c->ansi), c->cbcls, c->cbwnd, c->system ? NULL : inst, c->icon, c->cursor, c->brush, c->menu, name, c->iconsm };
		if (!c->ansi) o->lpfnWndProc = c->proc;
	}
	user_unlock();
	if (!a) SetLastError(ERROR_CLASS_DOES_NOT_EXIST);
	return a;
}
EXPORT WINBOOL WINAPI GetClassInfoExA(HINSTANCE inst, LPCSTR name, LPWNDCLASSEXA o)
{
	AUTOFREE WCHAR *w = IS_INTRESOURCE(name) ? NULL : wide_of(CP_ACP, name, -1);
	user_lock();
	struct cls *c = class_find(w ? w : (LPCWSTR)name, inst);
	if (!c) { user_unlock(); BOOL more = class_more(w ? w : (LPCWSTR)name); user_lock(); if (more) c = class_find(w ? w : (LPCWSTR)name, inst); }
	ATOM a = c ? c->atom : 0;
	if (c && o) {
		UINT cb = o->cbSize;
		*o = (WNDCLASSEXA){ cb, c->style, c->ansi ? c->proc : proc_handle(c->proc, FALSE), c->cbcls, c->cbwnd, c->system ? NULL : inst, c->icon, c->cursor, c->brush, IS_INTRESOURCE(c->menu) ? (char *)c->menu : c->menua, name, c->iconsm };
	}
	user_unlock();
	if (!a) SetLastError(ERROR_CLASS_DOES_NOT_EXIST);
	return a;
}
EXPORT WINBOOL WINAPI GetClassInfoW(HINSTANCE inst, LPCWSTR name, LPWNDCLASSW o)
{
	WNDCLASSEXW w = { .cbSize = sizeof w };
	BOOL r = GetClassInfoExW(inst, name, &w);
	if (r && o) *o = (WNDCLASSW){ w.style, w.lpfnWndProc, w.cbClsExtra, w.cbWndExtra, w.hInstance, w.hIcon, w.hCursor, w.hbrBackground, w.lpszMenuName, w.lpszClassName };
	return r;
}
EXPORT WINBOOL WINAPI GetClassInfoA(HINSTANCE inst, LPCSTR name, LPWNDCLASSA o)
{
	WNDCLASSEXA w = { .cbSize = sizeof w };
	BOOL r = GetClassInfoExA(inst, name, &w);
	if (r && o) *o = (WNDCLASSA){ w.style, w.lpfnWndProc, w.cbClsExtra, w.cbWndExtra, w.hInstance, w.hIcon, w.hCursor, w.hbrBackground, w.lpszMenuName, w.lpszClassName };
	return r;
}

EXPORT int WINAPI GetClassNameW(HWND h, LPWSTR b, int n)
{
	struct wnd *w = wnd_get(h);
	if (!w || n <= 0) return 0;
	WCHAR num[8];
	const WCHAR *s = w->cls->name;
	if (!s) { char t[8]; _snprintf(t, sizeof t, "#%d", w->cls->atom); for (int i = 0; i < 8; i++) if (!(num[i] = t[i])) break; s = num; }
	wcs_copy(b, s, n);
	return (int)wcslen(b);
}
EXPORT int WINAPI GetClassNameA(HWND h, LPSTR b, int n)
{
	WCHAR w[256];
	if (n <= 0 || !GetClassNameW(h, w, 256)) return 0;
	AUTOFREE char *a = ansi_of(CP_ACP, w, -1);
	int k = min((int)strlen(a), n - 1);
	memcpy(b, a, k);
	b[k] = 0;
	return k;
}
EXPORT UINT WINAPI RealGetWindowClassW(HWND h, LPWSTR b, UINT n) { return GetClassNameW(h, b, n); }
EXPORT UINT WINAPI RealGetWindowClassA(HWND h, LPSTR b, UINT n) { return GetClassNameA(h, b, n); }

/* GetClassLongPtr and friends: size 8 for the Ptr calls */
static ULONG_PTR class_long(HWND h, int i, BOOL set, ULONG_PTR v, int size, BOOL ansi)
{
	struct wnd *w = wnd_get(h);
	ULONG_PTR old = 0;
	if (!w) return 0;
	struct cls *c = w->cls;
	if (i >= 0) {
		if (i + size > c->cbcls) { SetLastError(ERROR_INVALID_INDEX); return 0; }
		memcpy(&old, c->extra + i, size);
		if (set) memcpy(c->extra + i, &v, size);
		return old;
	}
	switch (i) {
#define FIELD(gcl, type, f) case gcl: old = (ULONG_PTR)c->f; if (set) c->f = (type)v; break
	FIELD(GCLP_HBRBACKGROUND, HBRUSH, brush);
	FIELD(GCLP_HCURSOR, HCURSOR, cursor);
	FIELD(GCLP_HICON, HICON, icon);
	FIELD(GCLP_HICONSM, HICON, iconsm);
	FIELD(GCLP_HMODULE, HINSTANCE, inst);
	FIELD(GCL_STYLE, UINT, style);
	FIELD(GCL_CBWNDEXTRA, int, cbwnd);
#undef FIELD
	case GCL_CBCLSEXTRA: old = c->cbcls; break;
	case GCW_ATOM: old = c->atom; break;
	case GCLP_WNDPROC:
		old = (ULONG_PTR)(c->ansi == ansi ? c->proc : proc_handle(c->proc, c->ansi));
		if (set) { BOOL a = ansi; c->proc = proc_resolve((WNDPROC)v, &a); c->ansi = a; }
		break;
	case GCLP_MENUNAME:
		old = IS_INTRESOURCE(c->menu) || !ansi ? (ULONG_PTR)c->menu : (ULONG_PTR)c->menua;
		if (set) {
			if (IS_INTRESOURCE((void *)v)) { c->menu = (WCHAR *)v; c->menua = NULL; }
			else if (ansi) { c->menu = wide_of(CP_ACP, (char *)v, -1); c->menua = ansi_of(CP_ACP, c->menu, -1); }
			else { c->menu = wcs_dup((WCHAR *)v); c->menua = ansi_of(CP_ACP, c->menu, -1); }
		}
		break;
	default: SetLastError(ERROR_INVALID_INDEX);
	}
	if (set && (i == GCLP_HICON || i == GCLP_HICONSM)) { struct wnd *t = top_of(w); if (t) native_icon(t); }
	return size == 4 ? (ULONG)old : old;
}
EXPORT ULONG_PTR WINAPI GetClassLongPtrW(HWND h, int i) { return class_long(h, i, FALSE, 0, sizeof(LONG_PTR), FALSE); }
EXPORT ULONG_PTR WINAPI GetClassLongPtrA(HWND h, int i) { return class_long(h, i, FALSE, 0, sizeof(LONG_PTR), TRUE); }
EXPORT ULONG_PTR WINAPI SetClassLongPtrW(HWND h, int i, LONG_PTR v) { return class_long(h, i, TRUE, v, sizeof v, FALSE); }
EXPORT ULONG_PTR WINAPI SetClassLongPtrA(HWND h, int i, LONG_PTR v) { return class_long(h, i, TRUE, v, sizeof v, TRUE); }
#ifdef _WIN64                                   /* else the headers give the ones above these names */
EXPORT DWORD WINAPI GetClassLongW(HWND h, int i) { return (DWORD)class_long(h, i, FALSE, 0, 4, FALSE); }
EXPORT DWORD WINAPI GetClassLongA(HWND h, int i) { return (DWORD)class_long(h, i, FALSE, 0, 4, TRUE); }
EXPORT DWORD WINAPI SetClassLongW(HWND h, int i, LONG v) { return (DWORD)class_long(h, i, TRUE, v, 4, FALSE); }
EXPORT DWORD WINAPI SetClassLongA(HWND h, int i, LONG v) { return (DWORD)class_long(h, i, TRUE, v, 4, TRUE); }
#endif
EXPORT WORD WINAPI GetClassWord(HWND h, int i) { return (WORD)class_long(h, i, FALSE, 0, 2, FALSE); }
EXPORT WORD WINAPI SetClassWord(HWND h, int i, WORD v) { return (WORD)class_long(h, i, TRUE, v, 2, FALSE); }
