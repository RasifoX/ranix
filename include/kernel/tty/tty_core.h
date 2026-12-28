/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef TTY_CORE_H
#define TTY_CORE_H

#include <uapi/types.h>
#include <kernel/vfs.h>

void tty_core_init(void);
void tty_task_gone(pid_t pid);   /* a task exits: gives back a console it held */
void tty_input_char(char c);
/* Whoever takes bytes out of a receive FIFO holds this while it does, from the
 * first read to the last tty_input_char: two CPUs draining one FIFO at once (the
 * interrupt on one, the tick or a reader's poll on another) each pass on what
 * they got as they got it, and a pasted line arrives shuffled. 0: someone else is
 * draining and empties the FIFO before letting go; a byte that lands after its
 * last look is the next tick's. */
int  tty_rx_begin(uint64_t *flags);
void tty_rx_end(uint64_t flags);
void tty_input_str(const char *s);
void tty_input_raw(uint8_t b);   /* a K_RAW/K_MEDIUMRAW byte: no evdev echo */
void tty_flush_input(void);
void *tty_console_obj(void);     /* the console's tty, as process->ctty holds it */
/* KD*, VT_* and TIOCLINUX on the console (vt_ioctl.c): 1 when cmd is one */
int  vt_ioctl(int vt, uint32_t cmd, uint64_t arg, int *ret);   /* vt: the VT the file is on */
uint32_t vt_switch_gen(void);   /* how many VT switches were made: sysfs tty0/active's change mark */
extern struct poll_src vt_switch_src;   /* told of each */
int  tty_is_vt(const void *obj);
int  tty_vt_of(const void *obj);   /* the VT obj is the line discipline of, 0 none */
void tty_vt_flush_input(int n);    /* drop VT n's unread input (KDSKBMODE) */
int  tty_vt_made(int n);           /* VT n (1..FB_TTY_VTS) was opened, or is in front */
const char *tty_vt_name(int n);    /* "tty5" */
int  tty_vt_unused(void);         /* VT_OPENQRY: first VT nobody has open, -1 none */
int  tty_vt_used_mask(void);      /* bit n: VT n open now */
int  vt_switch(int n);            /* bring VT n in front (VT_ACTIVATE, Alt+Fn) */  /* one of the VTs' ttys (a controlling terminal on the console) */
void vt_task_gone(pid_t pid);

/* TIOCCONS on f: /dev/console undoes the redirect, another terminal takes it */
int tty_tioccons(vfs_file_t *f);
void tty_redirect_gone(const void *tty);   /* tty hangs up */

#endif
