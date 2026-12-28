/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * rxgui.h: between our Windows DLLs (PE) and the ELF modules that reach the
 * desktop: win_x11.so and win_wl.so (windows, input, clipboard), win_font.so
 * (font files). Only fixed-width types: both the mingw and the native compiler
 * read it. PE code calls through sysv_abi pointers.
 *
 * All coordinates are pixels of the virtual screen unless a line says otherwise.
 */
#ifndef RANIX_WIN_RXGUI_H
#define RANIX_WIN_RXGUI_H

#include <stdint.h>

#ifndef RX_SYSV
#define RX_SYSV __attribute__((sysv_abi))
#endif

typedef struct { int32_t left, top, right, bottom; } rx_rect;

/* ---- windows ------------------------------------------------------------- */

#define RXW_FRAME    0x0001u            /* the desktop draws title bar and border */
#define RXW_RESIZE   0x0002u
#define RXW_MINBOX   0x0004u
#define RXW_MAXBOX   0x0008u
#define RXW_POPUP    0x0010u            /* menu, tooltip, list of a combo box: placed by us, never focused */
#define RXW_TOPMOST  0x0020u
#define RXW_TOOL     0x0040u            /* not in the task bar */
#define RXW_ALPHA    0x0080u            /* the surface has premultiplied alpha */
#define RXW_NOFOCUS  0x0100u
#define RXW_DIALOG   0x0200u
#define RXW_THROUGH  0x0400u            /* the pointer goes through */
#define RXW_DISABLED 0x0800u            /* takes no focus now: a modal window is above */
#define RXW_ANYPLACE 0x1000u            /* the desktop may choose the place */

enum { RXS_HIDDEN, RXS_NORMAL, RXS_MINIMIZED, RXS_MAXIMIZED, RXS_FULLSCREEN };

typedef struct {
	uint64_t cookie;                /* comes back in every event of the window */
	uint64_t owner;                 /* native window it belongs to, 0 = none */
	uint32_t flags, state;
	rx_rect r;                      /* what is inside the desktop's frame */
	int32_t minw, minh, maxw, maxh; /* 0 = no limit */
	const char *title;              /* UTF-8 */
	uint32_t opacity;               /* 0..255 */
	uint32_t noactivate;            /* map it without asking for the focus */
} rx_wincfg;

/* what of rx_wincfg changed */
#define RXC_RECT    0x01u
#define RXC_FLAGS   0x02u
#define RXC_STATE   0x04u
#define RXC_LIMITS  0x08u
#define RXC_TITLE   0x10u
#define RXC_OWNER   0x20u
#define RXC_OPACITY 0x40u

/* shared pixels: 32 bits, blue in the lowest byte */
typedef struct {
	void *bits;
	int32_t width, height, stride;
	uint64_t id;
} rx_buffer;

/* ---- events -------------------------------------------------------------- */

enum {
	RXE_NONE,
	RXE_KEY,                        /* a: evdev key code, b: 1 down, 0 up, 2 repeated */
	RXE_MOTION,                     /* x, y */
	RXE_BUTTON,                     /* x, y; a: 1 left 2 right 3 middle 4 back 5 forward; b: down */
	RXE_WHEEL,                      /* x, y; a: delta (120 a notch), b: 1 = horizontal */
	RXE_ENTER, RXE_LEAVE,           /* x, y */
	RXE_FOCUS,                      /* a: 1 in, 0 out */
	RXE_CLOSE,
	RXE_PLACED,                     /* r: the inner rectangle now; a: RXS_*; b: 1 = the user or the desktop did it */
	RXE_EXPOSE,                     /* r, relative to the window: put the pixels again */
	RXE_RAWMOTION,                  /* x, y: relative, unaccelerated */
	RXE_RAWBUTTON,                  /* a, b as RXE_BUTTON */
	RXE_RAWWHEEL,                   /* a, b as RXE_WHEEL */
	RXE_MONITORS,                   /* the list of monitors changed */
	RXE_KEYMAP,                     /* another keyboard layout */
	RXE_TEXT,                       /* text: an input method committed this (UTF-8) */
	RXE_PREEDIT,                    /* text: being composed; a: cursor in characters */
	RXE_CLIPLOST,                   /* somebody else has the clipboard now */
	RXE_CLIPASK,                    /* a: request number, text: target wanted; answer with clip_reply */
	RXE_DRAGOVER,                   /* x, y */
	RXE_DRAGLEAVE,
	RXE_DROP,                       /* x, y; text: file names, one a line */
	RXE_GRABLOST,
	RXE_WOKEN,                      /* wake() was called */
	RXE_GONE                        /* the connection to the desktop broke */
};

typedef struct {
	uint32_t type;
	uint32_t time;                  /* ms, CLOCK_MONOTONIC */
	uint64_t cookie;
	int32_t x, y;
	int32_t a, b;
	rx_rect r;
	char *text;                     /* free with the driver's release() */
} rx_event;

/* ---- monitors ------------------------------------------------------------- */

typedef struct {
	rx_rect r, work;
	int32_t primary, hz1000;        /* refresh rate in mHz */
	int32_t mmw, mmh;
	int32_t depth;
	char name[32], model[64];
} rx_monitor;

typedef struct { int32_t w, h, hz1000; } rx_mode;

/* ---- keyboard ------------------------------------------------------------- */

#define RXK_SHIFT 1u
#define RXK_ALTGR 2u
#define RXK_CAPS  4u
#define RXK_NUM   8u
#define RXK_DEAD  0x80000000u           /* the character is a dead key: its spacing form */

typedef struct {
	char layout[32];                /* XKB name: "us", "tr", "de(nodeadkeys)" */
	uint32_t groups, group;         /* number of layouts, the active one */
	uint32_t ch[256][16];           /* evdev key code, RXK_* combination: UTF-32 character, 0 = none */
} rx_keymap;

/* ---- the driver ------------------------------------------------------------- */

#define RX_GUI_X11     1u
#define RX_GUI_WAYLAND 2u

typedef struct {
	uint32_t size, kind;
	/* connect; 0 or an errno value. appid: name of the program for the desktop */
	int (RX_SYSV *open)(const char *appid);
	void (RX_SYSV *close)(void);
	/* the input thread only: up to max events, 0 after `ms` (-1 = forever) */
	int (RX_SYSV *wait)(rx_event *ev, int max, int ms);
	void (RX_SYSV *wake)(void);
	void (RX_SYSV *release)(void *p);

	uint64_t (RX_SYSV *window)(const rx_wincfg *);                  /* new native window */
	void (RX_SYSV *change)(uint64_t win, uint32_t what, const rx_wincfg *);
	void (RX_SYSV *destroy)(uint64_t win);
	void (RX_SYSV *restack)(uint64_t win, uint64_t above, int bottom);  /* above 0 = top */
	void (RX_SYSV *activate)(uint64_t win);
	void (RX_SYSV *attention)(uint64_t win, int on);
	void (RX_SYSV *icon)(uint64_t win, const uint32_t *argb, int w, int h);
	void (RX_SYSV *shape)(uint64_t win, const rx_rect *, int n);    /* n -1 = whole window */
	void (RX_SYSV *drag)(uint64_t win, int edge, int x, int y);     /* user moves (edge 0) or sizes (WMSZ_*) the window from now on */

	int (RX_SYSV *buffer)(rx_buffer *, int w, int h);
	void (RX_SYSV *buffer_free)(rx_buffer *);
	/* 0 = shown or on its way, 1 = busy: ask again (RXE_WOKEN comes when it is free) */
	int (RX_SYSV *present)(uint64_t win, const rx_buffer *, const rx_rect *, int n);
	int (RX_SYSV *capture)(const rx_rect *, uint32_t *bgrx, int stride);

	uint64_t (RX_SYSV *cursor)(const uint32_t *argb, int w, int h, int hotx, int hoty);     /* premultiplied */
	uint64_t (RX_SYSV *cursor_named)(const char *name);             /* of the desktop's theme, 0 = it has none */
	void (RX_SYSV *cursor_free)(uint64_t);
	void (RX_SYSV *cursor_set)(uint64_t win, uint64_t cursor);      /* 0 = hidden */
	void (RX_SYSV *pointer)(int *x, int *y, uint32_t *buttons);
	void (RX_SYSV *warp)(int x, int y);
	int (RX_SYSV *grab)(uint64_t win, const rx_rect *confine);      /* confine NULL = no limits */
	void (RX_SYSV *ungrab)(void);
	void (RX_SYSV *raw_input)(int on);

	int (RX_SYSV *keymap)(rx_keymap *, int group);                  /* group -1 = the active one */
	void (RX_SYSV *leds)(uint32_t *caps_num_scroll);                /* bits 0, 1, 2 */
	void (RX_SYSV *text_input)(uint64_t win, int on, const rx_rect *caret);

	int (RX_SYSV *monitors)(rx_monitor *, int max);
	int (RX_SYSV *modes)(const char *monitor, rx_mode *, int max);
	int (RX_SYSV *set_mode)(const char *monitor, const rx_mode *);  /* NULL = as it was */
	int (RX_SYSV *gamma)(const char *monitor, uint16_t *rgb256x3, int set);
	int (RX_SYSV *dpi)(void);
	int (RX_SYSV *managed)(void);   /* 1: a window manager draws frames and gives the focus */

	/* clipboard: targets are MIME types or X11 names */
	int (RX_SYSV *clip_own)(uint64_t win, const char *const *targets, int n);
	void (RX_SYSV *clip_reply)(int request, const void *data, uint64_t len);
	int (RX_SYSV *clip_targets)(char *buf, int size);               /* one a line; returns the length */
	int64_t (RX_SYSV *clip_get)(const char *target, void **data);   /* release() it; -1 = none */

	void (RX_SYSV *beep)(void);

	/* 3D: a native child window over part of `win` */
	uint64_t (RX_SYSV *child)(uint64_t win, const rx_rect *, uint32_t visual);
	void (RX_SYSV *child_place)(uint64_t child, uint64_t win, const rx_rect *, int visible);
	void (RX_SYSV *child_free)(uint64_t child);
	/* what other programs call the child (0 = only the connection) */
	void (RX_SYSV *native)(uint64_t child, uint64_t *handle, void **display, char *name, int namesize, uint32_t *visual, uint32_t *depth);
} rx_gui;

/* the one symbol a driver exports */
#define RX_GUI_SYMBOL "rx_gui_driver"
typedef const rx_gui *(RX_SYSV *rx_gui_driver_fn)(void);

/* ---- fonts: win_font.so ------------------------------------------------------ */

typedef struct {
	const char *file;
	int32_t index;                  /* face in the file, named instance in bits 16-30 */
	const char *family;             /* UTF-8, English when there is one: the name GDI goes by (four styles at most) */
	const char *group;              /* the name of all its weights and widths together, or NULL */
	const char *style, *fullname;
	const char *local;              /* family name in the user's language, or NULL */
	int32_t weight, italic, fixed;
	uint32_t charsets[2];           /* as OS/2 ulCodePageRange1-2, from the languages it can write */
} rx_fontinfo;

/* sizes in font units */
typedef struct {
	int32_t upem, ascent, descent, linegap;         /* hhea; descent positive downwards */
	int32_t winascent, windescent;
	int32_t typoascent, typodescent, typolinegap;
	int32_t avgwidth, maxwidth, xheight, capheight;
	int32_t underpos, underthick, strikepos, strikethick;
	int32_t subx, suby, subox, suboy, supx, supy, supox, supoy;
	int32_t weight, first, last, dflt, brk, glyphs;
	int32_t slant;                  /* italic angle in tenths of a degree */
	int32_t bbox[4];                /* xmin ymin xmax ymax */
	int32_t fixed, italic, symbol, truetype, macstyle, fstype, fsselection, cff, familyclass;
	uint32_t unicodes[4], charsets[2];              /* OS/2 ulUnicodeRange1-4, ulCodePageRange1-2 */
	uint8_t panose[10];
	char vendor[4];
} rx_facemetrics;

#define RXF_BOLD   1u                   /* embolden */
#define RXF_ITALIC 2u                   /* slant */
#define RXF_MONO   4u                   /* black and white */
#define RXF_LCD    8u                   /* three samples a pixel, left first */
#define RXF_NOHINT 16u

typedef struct {
	int32_t left, top;              /* of the bitmap from the pen position, y up */
	int32_t w, h, pitch;
	int32_t advance;                /* whole pixels, grid fitted, before the matrix */
	int32_t advx, advy;             /* 26.6, after the matrix, y up */
	int32_t lsb, bw;                /* before the matrix: left bearing and black width in pixels */
	uint8_t *bits;                  /* 8 bits a sample; 1 bit with RXF_MONO; 3 samples a pixel with RXF_LCD. Lives until size_close */
} rx_glyph;

typedef struct { int32_t x, y; } rx_pt26;       /* 26.6, y up */

typedef struct {
	uint32_t size;
	const rx_fontinfo *(RX_SYSV *list)(int *n);     /* every installed scalable face, once */
	/* the face the desktop would take for a family it does not have, or (ch not 0) for a character; 0 = none */
	int (RX_SYSV *match)(const char *family, int weight, int italic, int fixed, uint32_t ch, const char **file, int *index);
	/* metrics straight from the file, without opening the face */
	int (RX_SYSV *brief)(const char *file, int index, rx_facemetrics *);
	void *(RX_SYSV *face_open)(const char *file, int index, const void *mem, uint64_t len);
	void (RX_SYSV *face_close)(void *face);
	void (RX_SYSV *face_metrics)(void *face, rx_facemetrics *);
	uint32_t (RX_SYSV *face_glyph)(void *face, uint32_t ch);
	uint32_t (RX_SYSV *face_chars)(void *face, uint32_t (*ranges)[2], uint32_t max);        /* first and last of every run it has */
	int64_t (RX_SYSV *face_table)(void *face, uint32_t tag, uint64_t off, void *buf, uint64_t len);
	int (RX_SYSV *face_kern)(void *face, int32_t (*pairs)[3], int max);     /* glyph, glyph, font units */
	int (RX_SYSV *face_names)(void *face, int id, uint16_t *utf16, int max);        /* name table entry */
	/* one size of a face: ppem in 26.6, matrix 16.16 xx xy yx yy (NULL = none) */
	void *(RX_SYSV *size_open)(void *face, int32_t ppemx, int32_t ppemy, const int32_t *matrix, uint32_t flags);
	void (RX_SYSV *size_close)(void *sz);
	int (RX_SYSV *glyph)(void *sz, uint32_t gid, rx_glyph *);
	int (RX_SYSV *glyph_width)(void *sz, uint32_t gid, int32_t *advance, int32_t *lsb, int32_t *bw);
	/* outline as contours: tags 0 = on the curve, 1 = quadratic control, 2 = cubic control; ends = last point of each. Returns the
	 * number of points, whatever maxpt is; -1 = no such glyph */
	int (RX_SYSV *outline)(void *sz, uint32_t gid, rx_pt26 *pt, uint8_t *tag, int32_t *ends, int maxpt, int maxends, int *nends);
	int (RX_SYSV *smooth)(void);    /* what the user asked for: 0 black and white, 1 grey, 2 RGB, 3 BGR */
} rx_fonts;

#define RX_FONTS_SYMBOL "rx_fonts_driver"
typedef const rx_fonts *(RX_SYSV *rx_fonts_driver_fn)(void);

#endif
