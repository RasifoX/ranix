/* SPDX-License-Identifier: EUPL-1.2 */
/* win_x11.h: what the files of win_x11.so share */
#ifndef RANIX_WIN_X11_H
#define RANIX_WIN_X11_H

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/XKBlib.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "rxgui.h"

struct win {
	struct win *next;               /* of the same hash */
	Window id;
	uint64_t cookie;
	uint32_t flags, state;          /* as asked for */
	uint32_t seen;                  /* RXS_* as the window manager says */
	int mapped, child;
	int x, y, w, h;                 /* last known place on the screen, inside the frame */
	unsigned long placed;           /* serial of our last request about the place */
	int32_t limits[4];
	GC gc;
	Colormap cmap;
	Visual *visual;
	int depth;
	int busy;                       /* a put of shared pixels is on its way */
	int waited;                     /* somebody asked while it was busy */
	int visible;                    /* child: shown now */
	XIC ic;
	Window owner;
};

extern Display *dpy;
extern Window root, helper;             /* helper: owns the clipboard, takes messages */
extern int xi_opcode, xfixes_event, randr_event, xkb_event;
extern pthread_mutex_t lock;            /* windows and the lists of this module; never held during a round trip of a slow kind */
extern Time last_time;                  /* of the last input: what the window manager wants to see */

enum { A_WM_PROTOCOLS, A_WM_DELETE_WINDOW, A_WM_TAKE_FOCUS, A_WM_STATE, A_WM_CHANGE_STATE, A_NET_WM_PING, A_NET_WM_PID, A_NET_WM_NAME, A_NET_WM_STATE, A_NET_WM_STATE_FULLSCREEN,
	A_NET_WM_STATE_MAXIMIZED_VERT, A_NET_WM_STATE_MAXIMIZED_HORZ, A_NET_WM_STATE_HIDDEN, A_NET_WM_STATE_ABOVE, A_NET_WM_STATE_SKIP_TASKBAR, A_NET_WM_STATE_SKIP_PAGER,
	A_NET_WM_STATE_DEMANDS_ATTENTION, A_NET_WM_WINDOW_TYPE, A_NET_WM_WINDOW_TYPE_NORMAL, A_NET_WM_WINDOW_TYPE_DIALOG, A_NET_WM_WINDOW_TYPE_UTILITY, A_NET_WM_WINDOW_TYPE_POPUP_MENU,
	A_NET_WM_WINDOW_OPACITY, A_NET_WM_BYPASS_COMPOSITOR, A_NET_WM_ICON, A_NET_WM_USER_TIME, A_NET_WM_MOVERESIZE, A_NET_ACTIVE_WINDOW, A_NET_WORKAREA, A_NET_CURRENT_DESKTOP,
	A_NET_SUPPORTING_WM_CHECK, A_NET_SUPPORTED, A_MOTIF_WM_HINTS, A_UTF8_STRING, A_CLIPBOARD, A_TARGETS, A_TIMESTAMP, A_MULTIPLE, A_INCR, A_RANIX_CLIP, A_XdndAware, A_XdndEnter,
	A_XdndPosition, A_XdndStatus, A_XdndLeave, A_XdndDrop, A_XdndFinished, A_XdndSelection, A_XdndActionCopy, A_XdndTypeList, A_TEXT_URI_LIST, NATOMS };
extern Atom atom[NATOMS];

uint32_t now_ms(void);
void x_wake(void);
/* after an answer from the server read by any thread: events that came with it do not make the socket readable again */
static inline void round_done(void) { if (XQLength(dpy)) x_wake(); }
void queue_event(const rx_event *);     /* comes out of the next wait() */

struct win *win_find(Window id);        /* with the lock held */

/* reads a property; free with XFree. Returns the number of items */
unsigned long prop_get(Window w, Atom prop, Atom type, int format, unsigned char **data);

/* win_x11_input.c */
void keys_init(void);
int key_of(int keycode);                /* evdev code */
int x_keymap(rx_keymap *, int group);
void x_leds(uint32_t *);
int key_group(void);
void raw_event(XGenericEventCookie *, rx_event *);
void x_raw_input(int on);
uint64_t x_cursor(const uint32_t *argb, int w, int h, int hx, int hy);
uint64_t x_cursor_named(const char *name);
void x_cursor_free(uint64_t c);
void x_cursor_set(uint64_t win, uint64_t cursor);
void x_pointer(int *x, int *y, uint32_t *buttons);
void x_warp(int x, int y);
int x_grab(uint64_t win, const rx_rect *confine);
void x_ungrab(void);
void x_text_input(uint64_t win, int on, const rx_rect *caret);
void im_open(void);
XIC im_context(struct win *);

/* win_x11_desk.c */
int x_monitors(rx_monitor *, int max);
int x_modes(const char *name, rx_mode *, int max);
int x_set_mode(const char *name, const rx_mode *);
int x_gamma(const char *name, uint16_t *rgb, int set);
int x_dpi(void);
int x_clip_own(uint64_t win, const char *const *targets, int n);
void x_clip_reply(int request, const void *data, uint64_t len);
int x_clip_targets(char *buf, int size);
int64_t x_clip_get(const char *target, void **data);
int clip_event(XEvent *, rx_event *);   /* 1: the event was about the clipboard; ev->type set when user32 has to know */
int drop_event(XClientMessageEvent *, rx_event *);
void desk_init(void);
void desk_close(void);

#endif
