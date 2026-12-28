/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * user.h: what the files of user32.dll share.
 *
 * Windows, classes and queues live in this process. Every top-level window has
 * one native window and one surface of shared pixels; child windows are only
 * data here and draw into the surface of their top-level window. One input
 * thread listens to the desktop and puts raw events into the queue of the
 * thread that owns the window; that thread turns them into messages when it
 * asks for one.
 *
 * One lock guards all of it. It is never held while a window procedure, a hook
 * or anything else of the program runs, nor while a thread waits.
 */
#ifndef RANIX_WIN_USER_H
#define RANIX_WIN_USER_H

#define _USER32_
#define OEMRESOURCE
#define _WIN32_WINNT 0x0A00
#define WINVER 0x0A00
#define NTDDI_VERSION 0x0A000006
#include "nt.h"
#include <windowsx.h>
#include "rxgui.h"
#include "guidll.h"
#include "gdiuser.h"

struct wnd;

/* messages Windows has but does not document in the headers */
#define WM_ISACTIVEICON         0x0035
#define WM_SYSTIMER             0x0118
#define SWP_NOCLIENTSIZE        0x0800          /* in WM_WINDOWPOSCHANGED: the client area is as large as before */
#define SWP_NOCLIENTMOVE        0x1000
#define SWP_STATECHANGED        0x8000          /* minimized, maximized or restored */
#define WM_POPUPSYSTEMMENU      0x0313
#define WM_NCUAHDRAWCAPTION     0x00AE
#define WM_NCUAHDRAWFRAME       0x00AF

/* our own: work on a window that its own thread has to do */
#define WM_RX_REMOTE            0x80000101u
#define WM_RX_SHOW              0x80000102u
#define WM_RX_ACTIVATE          0x80000103u
LRESULT remote_run(struct wnd *, LPARAM);

/* ---- classes ------------------------------------------------------------------------ */

struct cls {
	struct cls *next;
	ATOM atom;
	WCHAR *name;                            /* NULL when it was registered by atom */
	HINSTANCE inst;
	UINT style;
	WNDPROC proc;
	BOOL ansi;                              /* proc wants ANSI */
	int cbcls, cbwnd;
	HICON icon, iconsm;
	HCURSOR cursor;
	HBRUSH brush;
	WCHAR *menu;                            /* name, or number as MAKEINTRESOURCE */
	char *menua;
	int users;
	BOOL system, gone;
	HDC dc;                                 /* CS_CLASSDC */
	BYTE *extra;
};

/* ---- windows ---------------------------------------------------------------------------- */

struct scroll { int min, max, page, pos, track; BOOL off[2]; };          /* off: up/left, down/right arrow */
struct prop { struct prop *next; ATOM atom; HANDLE data; BOOL text; };

struct queue;
struct wnd;

/* what a top-level window has beside a child */
struct top {
	struct rx_wsurf surf;                   /* first: gdi32 hands us this pointer back */
	struct wnd *w;
	int capw, caph;                         /* room in the pixels */
	uint64_t native;                        /* 0: nobody can see it */
	uint32_t flags, state;                  /* RXW_*, RXS_* the native window has now */
	RECT frame;                             /* thickness of what the desktop draws around the pixels */
	RECT placed;                            /* native rectangle as last told or heard */
	BOOL fresh;                             /* it was heard just now, nobody has answered to it yet */
	uint32_t heard;                         /* RXS_* the desktop told last; RXS_HIDDEN = nothing yet */
	RECT damage;                            /* drawn but not shown yet, surface coordinates */
	DWORD since;                            /* when the first of it was drawn */
	LONG dlock;                             /* spin lock for these two */
	BOOL wanted;                            /* the native window has to exist though nobody can see it yet */
	rx_buffer keyed_px;                     /* with a transparent colour: what the desktop gets */
	BOOL shown;                             /* the native window was made visible at least once */
	uint64_t cursor;
	BYTE alpha;
	BOOL layered, keyed;
	COLORREF key;
	WCHAR *title;
};

struct wnd {
	HWND h;
	struct wnd *parent, *owner;             /* parent: the desktop for top-level windows */
	struct wnd *child, *next, *prev;        /* first child = on top */
	struct cls *cls;
	WNDPROC proc;
	BOOL ansi;                              /* proc wants ANSI */
	DWORD style, ex;
	RECT r, c;                              /* window and client rectangle, in the client area of the parent */
	RECT normal;                            /* where it goes when it is restored */
	POINT minpos, maxpos;
	ULONG_PTR id;                           /* of a child */
	HMENU menu, sysmenu;
	HINSTANCE inst;
	LONG_PTR user;
	WCHAR *text;
	struct queue *q;
	HRGN update;                            /* relative to the window rectangle; NULL = nothing */
	HRGN shape;
	struct prop *props;
	struct scroll *sb;                      /* [2]: horizontal, vertical */
	HICON icon, iconsm;
	struct top *top;
	HDC owndc;
	DWORD help;
	void *ctl;                              /* data of our own controls */
	int cbextra;
	BYTE *extra;
	struct wnd *lastactive;                 /* popup of it that was active last */
	DWORD dlg;                              /* bits below */
	DWORD affinity;
	int dpictx;
	struct gfx *gfx;                        /* native child window for 3D */
	/* small things */
	unsigned erase : 1;                     /* background has to be erased before painting */
	unsigned ncpaint : 1;                   /* the frame has to be painted */
	unsigned internal : 1;                  /* WM_PAINT without a region: RDW_INTERNALPAINT */
	unsigned counted : 1;                   /* it is in q->npaint */
	unsigned dead : 1;                      /* DestroyWindow has begun */
	unsigned isdialog : 1;
	unsigned msgonly : 1;
	unsigned hidemenu : 1;
	unsigned firstshow : 1;
	unsigned caretdirty : 1;
	unsigned acceptfiles : 1;
	unsigned hot : 1;
	unsigned defplace : 1;
	unsigned nosize : 1;                    /* WM_SIZE for the first size is still owed */
	unsigned activecap : 1;                 /* caption drawn as active */
	unsigned touch : 1;
	unsigned noredraw : 1;                  /* WM_SETREDRAW took WS_VISIBLE away: the desktop still shows it */
};

/* every function that takes a handle starts here; NULL and ERROR_INVALID_WINDOW_HANDLE when there is no such window */
struct wnd *wnd_get(HWND);
struct wnd *wnd_peek(HWND);                     /* the same without an error */
struct wnd *wnd_mine(HWND);                     /* only one of this thread */
extern struct wnd *desktop, *msgroot;           /* roots of the visible and of the message-only windows */
static inline BOOL is_top(const struct wnd *w) { return w->parent == desktop; }
struct wnd *top_of(struct wnd *);               /* itself for a top-level one; NULL for message windows */
#define HND(w) ((w) ? (w)->h : NULL)

void user_lock(void), user_unlock(void);

/* where the client area of w (NULL: the screen) begins on the screen */
POINT client_origin(const struct wnd *);
RECT wnd_screen(const struct wnd *);            /* window rectangle on the screen */
RECT cli_screen(const struct wnd *);
BOOL wnd_visible(const struct wnd *);           /* with all its parents */
struct wnd *wnd_from_point(struct wnd *from, POINT screen, BOOL disabled_too);
struct wnd *wnd_below(struct wnd *, POINT screen);      /* the one under it: for windows that answer HTTRANSPARENT */
BOOL is_child(const struct wnd *parent, const struct wnd *w);
void z_unlink(struct wnd *), z_link(struct wnd *, struct wnd *after);   /* after: NULL = top, (void *)1 = bottom */
void nc_size(struct wnd *, RECT *r, BOOL send); /* window rectangle in, client rectangle out */
void frame_of(DWORD style, DWORD ex, BOOL menu, RECT *t);       /* thickness on each side, as AdjustWindowRectEx */
BOOL wnd_place(struct wnd *, HWND after, int x, int y, int cx, int cy, UINT flags);     /* SetWindowPos */
void wnd_state_changed(struct wnd *);           /* style, title, owner: tell the desktop */
void native_update(struct wnd *);
void native_title(struct wnd *);
void native_icon(struct wnd *);
void wnd_thread_gone(struct queue *);
BOOL wnd_text_set(struct wnd *, const WCHAR *);
BOOL show_window(struct wnd *, int cmd);
void minmax_info(struct wnd *, MINMAXINFO *);
BOOL wnd_destroy(struct wnd *);
struct wnd *active_next(struct wnd *);          /* who becomes active when this one goes */
BOOL has_frame(const struct wnd *);             /* the desktop draws its title bar */

/* ---- queues ---------------------------------------------------------------------------------- */

struct post { struct post *next; MSG m; };

struct sent {
	struct sent *next;                      /* in the queue of the receiver */
	struct queue *from, *to;                /* from NULL: nobody waits */
	HWND h;
	struct hook *hook;                      /* a low-level hook of the receiver instead of a window; msg is its code */
	UINT msg;
	WPARAM wp;
	LPARAM lp;
	BOOL ansi;
	LRESULT r;
	int state;                              /* 0 waiting, 1 being handled, 2 answered, 3 the receiver is gone */
	SENDASYNCPROC cb; ULONG_PTR cbdata;
	BOOL notify;                            /* the answer goes to cb in the sender's thread */
};

enum { HW_KEY, HW_MOTION, HW_BUTTON, HW_WHEEL, HW_FOCUS, HW_BLUR, HW_PLACED, HW_CLOSE, HW_LEAVE, HW_TEXT, HW_DROP, HW_RAW, HW_HOTKEY, HW_KEYMAP };
struct hw {
	struct hw *next;
	int kind;
	HWND top;                               /* window of the event */
	DWORD time;
	POINT pt;
	int a, b;                               /* key: vk and scan code; button: number and down; wheel: delta and direction */
	DWORD flags;                            /* key: LLKHF_*; mouse: LLMHF_* */
	RECT r;
	ULONG_PTR extra;
	WCHAR *text;
	RAWINPUT *raw;
	BOOL llseen;                            /* low-level hooks had it */
};

struct timer { struct timer *next; HWND h; UINT_PTR id; TIMERPROC proc; DWORD period; ULONGLONG due; BOOL sys, fired; struct queue *q; };

struct hook { struct hook *next, *grave; int id; HOOKPROC proc; HINSTANCE mod; DWORD tid; BOOL ansi; struct queue *q; HHOOK h; BOOL dead; };

/* keyboard and focus of a thread, or of several joined by AttachThreadInput */
struct input {
	int refs;
	struct wnd *focus, *active, *capture, *menu, *move;
	struct wnd *caret;
	BYTE keys[256];
	/* the click before, for double clicks */
	DWORD clicktime;
	POINT clickpt;
	HWND clickwnd;
	UINT clickmsg;
	HCURSOR cursor;
	int showcount;
	BOOL altalone;                          /* Alt went down and nothing else since */
	int capkind;                            /* hit code the capture belongs to (scroll bar, menu) */
};

struct queue {
	struct queue *next;
	DWORD tid;
	HANDLE ev;                              /* auto-reset */
	struct post *post, **postend;
	struct sent *sent, **sentend;
	struct hw *hw, **hwend;
	struct sent *cur;                       /* message from another thread being handled now */
	BOOL quit;
	int code;
	DWORD bits;                             /* QS_*: what came since the program last looked */
	DWORD want;                             /* QS_* the thread sleeps for, 0 = it runs */
	struct input *in;
	int npaint;                             /* windows that want WM_PAINT */
	struct hook *hooks[WH_MAX - WH_MIN + 1];
	POINT pt;
	DWORD time;
	LPARAM extra;
	int nwnd;                               /* windows it owns */
	HWND hover;                             /* TrackMouseEvent */
	HWND leave;
	BOOL leavenc;
	DWORD hovertime;
	POINT hoverpt;
	HWND under;                             /* window the pointer was over last */
	int incall;                             /* nesting of window procedures */
	int popups;                             /* menus open */
	int dpictx;
	DWORD layoutflags;
	uint32_t dead;                          /* accent waiting for its letter */
	HKL hkl;
	BOOL unicodekeys;
	struct wnd *dlgtop;
	ULONGLONG lastpeek;
	HWND lastpaint;                         /* the last one that got WM_PAINT: the next is somebody else */
	BOOL modaldlg;
	WCHAR surrogate;
	BOOL gone;
};

struct queue *queue_get(void);                  /* of this thread, made on the first call */
struct queue *queue_of(DWORD tid);              /* or NULL */
void queue_wake(struct queue *, DWORD bits);    /* with the lock held */
BOOL queue_post(struct queue *, HWND, UINT, WPARAM, LPARAM);
void queue_input(struct queue *, struct hw *);  /* takes over the event */
void queue_end(struct queue *);
void run_sent(struct queue *);                  /* handles what other threads sent */
DWORD now(void);

LRESULT call_proc(WNDPROC, BOOL ansi, HWND, UINT, WPARAM, LPARAM);              /* as it is, no translation */
LRESULT call_wnd(struct wnd *, UINT, WPARAM, LPARAM, BOOL ansi);        /* of this thread, translated when the procedure wants the other kind */
LRESULT send(struct wnd *, UINT, WPARAM, LPARAM);               /* SendMessageW */
LRESULT send_proc(WNDPROC, BOOL procansi, HWND, UINT, WPARAM, LPARAM, BOOL ansi);
LRESULT hook_call(int id, int code, WPARAM, LPARAM, BOOL ansi);         /* all hooks of this thread and the global ones; 0 = none */
BOOL hook_any(int id);
WNDPROC proc_handle(WNDPROC, BOOL ansi);        /* a stand-in pointer that remembers which kind it is */
WNDPROC proc_resolve(WNDPROC, BOOL *ansi);
BOOL peek(MSG *, HWND, UINT first, UINT last, UINT flags);
BOOL in_range(UINT m, UINT first, UINT last);
BOOL for_window(HWND filter, HWND);             /* does a filter want messages for that window? */
BOOL msg_loop_wait(void);
void timer_kill_window(HWND);
UINT_PTR timer_set(HWND, UINT_PTR id, UINT ms, TIMERPROC, BOOL sys);
BOOL timer_kill(HWND, UINT_PTR id, BOOL sys);

/* ---- input -------------------------------------------------------------------------------------- */

extern const rx_gui *drv;                       /* the desktop; NULL = there is none */
BOOL desk_open(void);                           /* connect, start the input thread */
void set_focus(struct wnd *), set_active(struct wnd *, int how, BOOL ask);      /* how: WA_ACTIVE, WA_CLICKACTIVE */
void wnd_forget(struct wnd *);                  /* focus, capture and so on when it goes */
int hw_message(struct queue *, struct hw *, MSG *, HWND filter, UINT first, UINT last, BOOL remove);       /* 0 used up, 1 a message, 2 not for this filter */
void hw_free(struct hw *);
void input_idle(struct queue *);                /* the thread has nothing to do: what could wait is done now */
void set_capture(struct wnd *, int kind);
struct wnd *capture_of(void);                   /* of the whole process */
extern struct wnd *foreground;                  /* active top-level window while the desktop's focus is ours */
extern HWND desk_focus;                         /* our window the desktop gave the keyboard to */
extern HWND desk_asked;                         /* the one we asked it for, not granted yet */
extern DWORD desk_askedtime;
void app_blur(struct queue *);                  /* another program is active now */
void ptr_capture_sync(void), ptr_clip_reset(void);
void ptr_enter(struct wnd *top);
struct wnd *popup_of(struct wnd *);             /* the window that is active in place of a disabled one */
void key_info(int evdev, UINT *scan, UINT *vk, BOOL *ext);
BOOL layout_altgr(void);
void keymap_told(struct queue *);
void raw_send(BOOL key, const struct hw *);
BOOL raw_nolegacy(BOOL key);
LRESULT raw_handle(RAWINPUT *);                 /* takes it over, gives the number a program sees */
void track_leave(struct queue *), track_at(struct queue *, struct wnd *, BOOL nc);
void pos_changed_by_desktop(struct wnd *, const RECT *inner, int state, BOOL user);
extern BYTE keys_now[256];                      /* the keyboard at this moment; bit 0: went down since somebody asked, bit 1: locked */
extern POINT pointer_now;
UINT vk_of_scan(UINT scan, BOOL ext);
void keymap_load(void);
int key_of_scan(UINT scan, BOOL ext, UINT vk);  /* evdev code */
int text_of_key(UINT vk, UINT scan, const BYTE *keys, WCHAR *out, int max, uint32_t *dead);
void cursor_apply(struct wnd *top, HCURSOR);
BOOL hotkey_check(struct queue *, UINT vk);     /* TRUE: the key was one, WM_HOTKEY is on its way */
void caret_forget(struct wnd *);
void caret_hide(void), caret_show(void);
RECT caret_rect(const struct wnd *);

/* ---- painting ------------------------------------------------------------------------------------- */

#ifndef DCX_USESTYLE
#define DCX_USESTYLE 0x00010000                 /* flags as style and class of the window say */
#endif
HRGN visible_region(struct wnd *, DWORD dcx);   /* surface coordinates; NULL = nothing visible */
void invalidate(struct wnd *, HRGN, UINT rdw);  /* region in client coordinates of w; NULL = all of it */
void paint_forget(struct wnd *);                /* nothing to paint any more */
void update_now(struct wnd *, UINT rdw);        /* sends WM_NCPAINT, WM_ERASEBKGND, WM_PAINT */
void dcs_refresh(struct wnd *top);              /* the visible parts changed */
void dcs_forget(struct wnd *);
HDC dc_get(struct wnd *, HRGN clip, DWORD dcx); /* clip in surface coordinates, taken over */
BOOL dc_release(HDC);
struct wnd *paint_next(struct queue *, HWND filter);    /* window that wants WM_PAINT */
BOOL surf_resize(struct top *, int w, int h);
void surf_free(struct top *);
void present(struct top *);                     /* lock held */
void present_thread(struct queue *);            /* what this thread drew */
DWORD present_late(void);                       /* input thread: shows what waited long enough; ms until the next */
void surf_scroll(struct wnd *top, int dx, int dy, HRGN dest);   /* surface coordinates */
POINT surf_origin(const struct wnd *top);       /* screen position of the first pixel */
void redraw_frame(struct wnd *);
void gfx_update(struct wnd *top);               /* native children follow their windows */
void gfx_forget(struct wnd *);                  /* those of w and of all below it */
void paint_init(void);

/* ---- colours, metrics, drawing ------------------------------------------------------------------------ */

int metric(int);
int dpi_now(void);
static inline int scale(int v) { return MulDiv(v, dpi_now(), 96); }
HFONT gui_font(int which);                      /* 0 message box and menus, 1 caption, 2 small caption */
const NONCLIENTMETRICSW *ncm(void);
void screen_changed(BOOL tell);
extern rx_monitor mons[16];
extern int nmons;
RECT screen_rect(void);                         /* all monitors */
RECT first_monitor(BOOL work);
int text_height(HFONT);
void draw_text_line(HDC, const WCHAR *, int n, RECT *, UINT fmt);

/* small pictures, draw.c */
void draw_arrow(HDC, const RECT *, int dir, COLORREF);          /* 0 up 1 down 2 left 3 right */
void draw_check(HDC, const RECT *, COLORREF);
void draw_push(HDC, const RECT *, UINT dfcs, BOOL deflt);
void draw_mark(HDC, const RECT *, UINT dfcs);
void draw_caption_button(HDC, const RECT *, int which, UINT dfcs);      /* 0 close 1 minimize 2 maximize 3 restore 4 help */
void draw_scroll_button(HDC, const RECT *, UINT dfcs);

/* menus */
int menu_bar_height(struct wnd *, int width);
void menu_bar_paint(struct wnd *, HDC, const RECT *);           /* the place of the bar in window coordinates */
void menu_bar_track(struct wnd *, POINT screen, BOOL keyboard, WCHAR key);
void menu_window_gone(struct wnd *);
void menu_tell_popups(struct wnd *, HMENU, UINT cmd);           /* WM_INITMENUPOPUP for the menu that holds a command */
HMENU system_menu(struct wnd *, BOOL revert);
void menus_register(void);

/* the frame, defwnd.c */
RECT caption_rect(struct wnd *);                                /* window coordinates; empty = we draw none */
RECT menu_rect(struct wnd *);
LRESULT sys_command(struct wnd *, WPARAM, LPARAM);
void frame_paint(struct wnd *);

/* scroll bars, scroll.c */
void scroll_paint(struct wnd *, HDC, int bar);
void scroll_track(struct wnd *, int bar, POINT screen);
RECT scroll_rect(struct wnd *, int bar);                        /* window coordinates */
void scroll_bar_draw(HDC, const RECT *, BOOL vert, const struct scroll *, int hot, BOOL pressed, BOOL enabled);

void controls_register(void);
struct icon {
	uint32_t *px;                           /* 0xAARRGGBB, multiplied with alpha */
	int w, h, hx, hy;
	BOOL cursor;
	uint64_t native;                        /* the driver's cursor */
	const char *name;                       /* what the theme calls it, best first, with | between */
	BOOL shared;                            /* lives as long as the process */
	HINSTANCE mod;
	WCHAR *res;
	HICON self;
	HBITMAP dib;                            /* in the size it was drawn last */
	int dw, dh;
};
HICON icon_load(HINSTANCE, const WCHAR *, int cx, int cy, UINT lr, BOOL cursor);
HICON icon_copy(HICON, int cx, int cy, UINT lr);
struct icon *icon_get(HICON);
void clip_thread(struct queue *);
void clip_ask(int request, const char *target);
void clip_lost(void);
void clip_window_gone(struct wnd *);
HGLOBAL files_from_uris(const char *, POINT at);                /* a DROPFILES list */
void event_notify(DWORD ev, HWND, LONG obj, LONG child);
int strid(HINSTANCE, UINT, WCHAR *, int);

/* rectangles */
static inline BOOL rc_empty(const RECT *r) { return r->left >= r->right || r->top >= r->bottom; }
static inline RECT rc_move(RECT r, int dx, int dy) { return (RECT){ r.left + dx, r.top + dy, r.right + dx, r.bottom + dy }; }
static inline BOOL rc_and(RECT *d, const RECT *a, const RECT *b)
{
	RECT r = { max(a->left, b->left), max(a->top, b->top), min(a->right, b->right), min(a->bottom, b->bottom) };
	if (rc_empty(&r)) { *d = (RECT){ 0, 0, 0, 0 }; return FALSE; }
	*d = r;
	return TRUE;
}
static inline void rc_or(RECT *d, const RECT *a)
{
	if (rc_empty(a)) return;
	if (rc_empty(d)) { *d = *a; return; }
	*d = (RECT){ min(a->left, d->left), min(a->top, d->top), max(a->right, d->right), max(a->bottom, d->bottom) };
}
static inline BOOL rc_has(const RECT *r, POINT p) { return p.x >= r->left && p.x < r->right && p.y >= r->top && p.y < r->bottom; }
static inline int rc_w(const RECT *r) { return r->right - r->left; }
static inline int rc_h(const RECT *r) { return r->bottom - r->top; }

#endif
