/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* USB boot keyboards for every host controller (xHCI, UHCI): an 8-byte boot
 * report against the last one becomes key presses and releases on the system
 * input (scancode set 1, as the PS/2 keyboard's), and a held key repeats. */
#ifndef DRIVERS_USB_HID_KBD_H
#define DRIVERS_USB_HID_KBD_H
#include <uapi/types.h>

/* r: the new 8-byte boot report; prev: the last one, updated; d: the
 * keyboard's evdev device (input_kbd_dev_add), or NULL */
struct input_dev;
void hid_kbd_report(struct input_dev *d, uint8_t prev[8], const uint8_t *r);
/* the same for one read by its report descriptor (hid_kbdmap.h): a bit for every usage
 * held; held: those before, updated */
void hid_kbd_keys(struct input_dev *d, uint8_t held[32], const uint8_t now[32]);
/* a held key's next repeat is due (from a tick) */
int  hid_kbd_repeat_due(void);
/* send it if due; the host controller's thread calls this */
void hid_kbd_repeat_run(void);

#endif
