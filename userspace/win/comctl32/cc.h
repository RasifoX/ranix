/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * cc.h: what the files of comctl32.dll share.
 *
 * Every control is a window class of its own that uses only what user32 and
 * gdi32 export. The struct of a control begins with struct base and hangs on the
 * window's first extra bytes. Text is UTF-16 inside; messages that end in A and
 * parents that want ANSI notifications are translated at the edge.
 */
#ifndef RANIX_WIN_CC_H
#define RANIX_WIN_CC_H
#define _COMCTL32_
#define _WIN32_WINNT 0x0A00
#define _WIN32_IE 0x0A00
#define WINVER 0x0A00
#define NTDDI_VERSION 0x0A000006
#define CINTERFACE
#define COBJMACROS
#define NONEWCONTROLS_
#include "nt.h"
#include <windowsx.h>
#include <objbase.h>
#include <commctrl.h>
#include "guidll.h"

extern HINSTANCE self;

struct base {
	HWND h;
	HFONT font;
	BOOL ansi;                              /* notifications with text go out in ANSI */
	int version;
	HIMAGELIST unused;
};

/* the control's struct; NULL before WM_NCCREATE and after WM_NCDESTROY */
static inline void *state_of(HWND h) { return (void *)GetWindowLongPtrW(h, 0); }
void *base_new(HWND, SIZE_T size);              /* in WM_NCCREATE */
void base_free(void *);                         /* in WM_NCDESTROY */
LRESULT base_proc(struct base *, HWND, UINT, WPARAM, LPARAM);           /* messages every control has, then DefWindowProc */
void cc_class(const WCHAR *name, WNDPROC, UINT style, int cursor);

static inline DWORD style_of(HWND h) { return (DWORD)GetWindowLongPtrW(h, GWL_STYLE); }
static inline int rc_w(const RECT *r) { return r->right - r->left; }
static inline int rc_h(const RECT *r) { return r->bottom - r->top; }
static inline BOOL rc_empty(const RECT *r) { return r->left >= r->right || r->top >= r->bottom; }
static inline POINT pt_of(LPARAM lp) { return (POINT){ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) }; }
int dpi_now(void);
static inline int scale(int v) { return MulDiv(v, dpi_now(), 96); }

LRESULT notify(struct base *, UINT code, void *hdr);                    /* fills the NMHDR at hdr and sends WM_NOTIFY; NULL: only a header */
LRESULT notify_to(HWND to, struct base *, UINT code, void *hdr);

/* text of a message: a UTF-16 copy to free with mem_put. NULL and LPSTR_TEXTCALLBACK stay what they are. */
#define IS_CB(s) ((ULONG_PTR)(s) == (ULONG_PTR)-1)
WCHAR *text_in(const void *, BOOL ansi);
void text_free(WCHAR *);
int text_out(const WCHAR *, void *buf, int max, BOOL ansi);             /* how many characters were copied */
static inline const WCHAR *txt(const WCHAR *s) { return s && !IS_CB(s) ? s : L""; }

/* painting through a bitmap, so that nothing flickers */
struct buf { HDC dc, to; HBITMAP b; HGDIOBJ old; RECT r; PAINTSTRUCT ps; HWND h; BOOL own; };
HDC buf_begin(struct buf *, HWND, HDC given);
void buf_end(struct buf *);

HFONT font_of(const struct base *);
int font_height(HFONT);
SIZE text_size(HFONT, const WCHAR *, int n);
void fill(HDC, const RECT *, COLORREF);
void frame(HDC, const RECT *, COLORREF);
void arrow(HDC, const RECT *, int dir, COLORREF);                       /* 0 up 1 down 2 left 3 right */
void hline(HDC, int x0, int x1, int y, COLORREF), vline(HDC, int x, int y0, int y1, COLORREF);
#define SYS(c) GetSysColor(COLOR_##c)
#define HOTBACK RGB(229, 243, 255)
#define HOTEDGE RGB(204, 232, 255)
#define SELBACK RGB(204, 232, 255)
#define SELEDGE RGB(153, 209, 255)
#define SELGREY RGB(217, 217, 217)
void track_leave(HWND);

/* image lists */
BOOL il_ok(HIMAGELIST);
SIZE il_size(HIMAGELIST);                       /* 0,0 for none */
void il_draw(HIMAGELIST, int i, HDC, int x, int y, UINT style, BOOL grey);

/* a field over an item, for changing its text: the owner gets WM_CC_EDITED with TRUE to take the text */
#define WM_CC_EDITED (WM_APP + 0x3f01)
HWND label_edit(HWND owner, const RECT *, const WCHAR *, HFONT);
void label_end(HWND edit, BOOL take);

void imagelist_init(void), toolbar_init(void), rebar_init(void), tab_init(void), status_init(void), tooltip_init(void), tree_init(void),
	header_init(void), list_init(void), updown_init(void), track_init(void), progress_init(void), link_init(void), comboex_init(void),
	hotkey_init(void), pager_init(void), ip_init(void), animate_init(void), nativefont_init(void);

/* documented, but not in every version of the headers */
#ifndef LVFI_SUBSTRING
#define LVFI_SUBSTRING 4
#endif
#ifndef TBM_SETPOSNOTIFY
#define TBM_SETPOSNOTIFY (WM_USER + 34)
#endif
#ifndef LM_GETIDEALSIZE
#define LM_GETIDEALSIZE LM_GETIDEALHEIGHT
#endif
#endif
