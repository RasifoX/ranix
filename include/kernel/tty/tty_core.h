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
int  vt_ioctl(uint32_t cmd, uint64_t arg, int *ret);
void vt_task_gone(pid_t pid);

#endif
