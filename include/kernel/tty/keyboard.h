/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_TTY_KEYBOARD_H
#define KERNEL_TTY_KEYBOARD_H

#include <uapi/types.h>
#include <kernel/tty/keymaps.h>

/* The console keyboard as Linux's drivers/tty/vt/keyboard.c has it: one
 * mode (KDSKBMODE), 256 keymaps of 256 keysyms (KDSKBENT), the function-key
 * strings (KDSKBSENT) and the accent table (KDSKBDIACRUC). Drivers hand in
 * what the key did, the keyboard decides what the tty reads. */

#define K_RAW       0x00   /* the scancode bytes as the keyboard sent them */
#define K_XLATE     0x01   /* characters, 8-bit */
#define K_MEDIUMRAW 0x02   /* keycodes, bit 7 set on release */
#define K_UNICODE   0x03   /* characters, UTF-8 */
#define K_OFF       0x04   /* nothing: the keys go to evdev only */

int  vt_kbd_mode(void);
int  vt_kbd_translating(void);                 /* K_XLATE or K_UNICODE */
void vt_kbd_rawbyte(uint8_t sc);               /* K_RAW: one byte from the keyboard */
void vt_kbd_keycode(uint16_t code, int down);  /* K_MEDIUMRAW: a key went down or up */
/* A pressed key through the keymaps (K_XLATE/K_UNICODE only): shift is the
 * KG_* bit mask, caps the CapsLock state. */
void vt_kbd_key(uint8_t keycode, unsigned shift, int caps);
void vt_kbd_func(int fn);                      /* a function key's string, as KDGKBSENT has it */

/* The built-in tables: KEYMAP_US or KEYMAP_TR (kernel/input.h), /sys/kernel/keymap */
void vt_kbd_load_builtin(int which);
void vt_kbd_init(void);

/* the K* keyboard ioctls; 1 when cmd was one of them, *ret the result */
int  vt_kbd_ioctl(int vt, uint32_t cmd, uint64_t arg, int perm, int *ret);   /* vt: the file's, 0 the front one */
void vt_kbd_task_gone(pid_t pid);
unsigned vt_kbd_shift_state(void);

/* CapsLock/NumLock/ScrollLock as KDGKBLED has them (LED_SCR 1, LED_NUM 2,
 * LED_CAP 4). The keyboard driver keeps them and lights the LEDs. */
uint8_t input_kbd_lockflags(void);
void    input_kbd_set_lockflags(uint8_t f);
void    vt_kbd_set_shift(unsigned shift);  /* the driver's KG_* modifiers, for TIOCL_GETSHIFTSTATE */

#endif
