/* SPDX-License-Identifier: EUPL-1.2 */
/* dlg.h: what the files of comdlg32.dll share */
#ifndef RANIX_WIN_DLG_H
#define RANIX_WIN_DLG_H
#define _COMDLG32_
#define COBJMACROS
#define _WIN32_WINNT 0x0A00
#define NTDDI_VERSION 0x0A000006
#include <stdarg.h>
#include "nt.h"
#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <commctrl.h>
#include <commdlg.h>
#include <cderr.h>
#include <dlgs.h>
#include "guidll.h"
#define SAME(a, b) (!memcmp(a, b, sizeof(GUID)))
extern HINSTANCE self;
extern DWORD last_error;                                        /* of CommDlgExtendedError */
int px(int n);                                                  /* n at 96 dpi */
INT_PTR run_dialog(HWND owner, DLGPROC, void *arg, DWORD style); /* a frame with no controls; the message font is set by add() */
HWND add(HWND, const WCHAR *cls, const WCHAR *text, DWORD style, int id, int x, int y, int w, int h);
HFONT dialog_font(void);
void center(HWND, int w, int h);                                 /* the client area gets that size */

/* controls a program adds to a file dialog */
enum { C_BUTTON, C_CHECK, C_EDIT, C_COMBO, C_RADIO, C_TEXT, C_MENU, C_SEPARATOR, C_GROUP };
struct citem { DWORD id; WCHAR *text; struct citem *next; };
struct custom { int kind; DWORD id; WCHAR *text; BOOL checked, dead, gone; DWORD chosen; struct citem *items; HWND h, h2; struct custom *next; };

enum { FOLDER_MAX = 1024, LONG_PATH = FOLDER_MAX + 400 };        /* a folder and one name of it; what is longer is refused, never cut */
struct ask {
	HWND owner, h;
	BOOL save;
	DWORD opt;                                              /* FOS_* */
	WCHAR *title, *ok, *cancel, *label, *ext;
	WCHAR **name, **spec; int ntype, type;                  /* type: from 1 */
	WCHAR folder[FOLDER_MAX], *file;                        /* file: what stands in the field, NULL for nothing */
	BOOL together;                                          /* the answer can only name files of one folder */
	struct custom *custom;
	WCHAR **out; int nout;
	/* the program's word: FALSE = no */
	BOOL (*may)(struct ask *);
	void (*told)(struct ask *, int what, DWORD id, DWORD v); /* what: T_* */
	void *me;
	/* of the dialog itself */
	HWND path, up, make, places, list, lname, ename, ltype, ctype, bok, bcancel;
	struct entry *e; int ne, sort; BOOL down, live;
	WCHAR wild[256];
	HIMAGELIST pics;
	WCHAR place[8][MAX_PATH]; int nplace;
};
enum { T_FOLDER, T_SELECT, T_TYPE, T_PRESS, T_CHECK, T_ITEM, T_START };
void ask_free(struct ask *);
BOOL ask_run(struct ask *);                                     /* TRUE: out has the paths */
BOOL ask_go(struct ask *, const WCHAR *folder);
WCHAR *text_of(HWND);                                           /* all of it, to free */
void file_set(struct ask *, const WCHAR *);
void ansi_fit(char *, int max, const WCHAR *);                  /* as many whole characters as fit, and the end */
void ask_name(struct ask *);                                    /* the field into file[] */
void custom_show(struct ask *, struct custom *);
void ask_layout(struct ask *);
#endif
