/* SPDX-License-Identifier: EUPL-1.2 */
/* names.h: classes and atoms, for the files that make windows */
#ifndef RANIX_WIN_NAMES_H
#define RANIX_WIN_NAMES_H
ATOM user_atom(const WCHAR *name, BOOL add);    /* number of a name; 0 = there is none */
const WCHAR *user_atom_name(ATOM);
struct cls *class_find(const WCHAR *name, HINSTANCE);   /* lock held */
BOOL class_more(const WCHAR *name);
ATOM class_system(const WCHAR *name, UINT style, WNDPROC proc, int extra, HCURSOR, HBRUSH);
extern HINSTANCE user_module;
#endif
