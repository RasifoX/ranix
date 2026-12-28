/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef FB_TTY_H
#define FB_TTY_H

#include <kernel/fb.h>

void fb_tty_init(fb_info_t *fb);
void fb_tty_start(void);                 /* the boot is over: a thread draws */
void fb_tty_sync(void);                  /* no thread will run again: whoever writes draws */
void fb_tty_write(const char *buf, size_t len);
void fb_tty_kernel_write(const char *buf, size_t len, int new_line);   /* a kernel line, from its start when new_line */
void fb_tty_console_write(const char *buf, size_t len);   /* programs' console output: kept for a reveal */
size_t fb_tty_console_tail(char *out, size_t cap);
void fb_tty_flush(void);                 /* the text is complete for now: have it drawn */
void fb_tty_drain(void);                 /* ... and wait until it is (not in an interrupt) */
void fb_tty_set_graphics(int on);
int  fb_tty_get_graphics(void);
void fb_tty_clear(void);
void fb_tty_get_size(int *cols, int *rows);
void fb_tty_get_cursor(int *col, int *row);
void fb_tty_get_font(int *w, int *h);     /* one cell in pixels */
void fb_tty_set_cover(int on);            /* the boot screen owns the pixels (splash.c) */
int  fb_tty_get_cover(void);

/* A display that shows memory of its own once a program has drawn on it, no longer
 * the firmware's framebuffer: the text goes there too, 32 bits a pixel, and show is
 * told what changed (x2, y2 exclusive). It may sleep unless last is set: then nothing
 * else runs any more (a panic). Not 0: not now, it is asked again. */
typedef struct {
	u8 *mem;
	u32 pitch, width, height;
	int (*show)(u32 x1, u32 y1, u32 x2, u32 y2, int last);
} fb_mirror_t;
void fb_tty_mirror(const fb_mirror_t *m);        /* NULL: none; the old memory is not written after this */
const u8 *fb_tty_glyph(u32 cp);           /* 8x16 bitmap, one byte a row */

/* Virtual terminals tty1..FB_TTY_VTS, as many as Linux has: each gets its own
 * screen when it is first opened; the one in front is drawn. The calls above act on the one in front. */
#define FB_TTY_VTS 63
int  fb_tty_active(void);                        /* 1..FB_TTY_VTS */
int  fb_tty_vt_ready(int n);                     /* make VT n's screen: 0, -ENXIO, -ENOMEM */
int  fb_tty_switch(int n);                       /* bring VT n in front */
void fb_tty_write_vt(int n, const char *buf, size_t len);   /* n 0: the one in front */
void fb_tty_get_cursor_vt(int n, int *col, int *row);

/* The 16 text colours of every VT, red, green and blue of each (GIO_CMAP, PIO_CMAP) */
#define FB_TTY_CMAP 48
void fb_tty_get_cmap(u8 *rgb);
void fb_tty_set_cmap(const u8 *rgb);

#endif
