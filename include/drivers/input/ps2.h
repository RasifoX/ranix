/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef PS2_H
#define PS2_H

#include <uapi/types.h>

void ps2_kbd_init(void);
/* USB HID reports enter the keyboard and mouse path here (ps2.c). Each USB
 * keyboard and mouse is its own evdev device (d, from the two adders below);
 * its keys and motion also reach the console, event0 and /dev/input/mice
 * unless a reader grabbed the device. code: set 1 scancode, 0x100 for an E0
 * one; scan: the EV_MSC MSC_SCAN value (the HID usage, 0x7xxxx), 0 for none.
 * dy and wheel: up positive. d may be NULL (no device: the shared paths only). */
struct input_dev;
struct input_dev_info;
void input_usb_key(struct input_dev *d, uint16_t code, int down, uint32_t scan);
void input_console_key(uint16_t code, int down);
void input_usb_mouse(struct input_dev *d, int dx, int dy, int wheel, int buttons);
/* A keyboard's or a mouse's eventN: the name, ids and phys filled by the
 * caller, the capability bits Linux gives such a device added here. */
struct input_dev *input_kbd_dev_add(struct input_dev_info *i);
struct input_dev *input_mouse_dev_add(struct input_dev_info *i, int wheel);
int  ps2_aux_report(char *buf, int len);          /* touchpad state for /sys */
/* the lock lights every keyboard shows: bit 0 NumLock, 1 CapsLock, 2 ScrollLock
 * (USB HID order), and a count that moves on each change */
uint8_t  input_kbd_leds(void);
uint32_t input_kbd_led_gen(void);

#endif
