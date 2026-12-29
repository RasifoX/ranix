/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* USB boot keyboard reports to the system input, shared by the host
 * controller drivers (drivers/usb/xhci.c, drivers/usb/uhci.c). */
#include <uapi/types.h>
#include <drivers/usb/hid_kbd.h>
#include <drivers/input/ps2.h>
#include <kernel/input_dev.h>
#include <kernel/time.h>
#include <kernel/board.h>

/* Key repeat: PS/2 keyboards do it themselves, USB ones leave it to the host,
 * at the delay and period of the keyboard's evdev device (EVIOCSREP sets them,
 * Linux's 250 ms and 33 ms until then). One key repeats at a time. */
static volatile uint16_t rep_code;
static struct input_dev *volatile rep_dev;
static volatile uint64_t rep_at;

#define E0 0x100
/* HID usage 0x04.. to scancode set 1, E0 for the extended ones */
static const uint16_t hid_sc[] = {
	0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,   /* a-m */
	0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C,   /* n-z */
	0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B,                     /* 1-0 */
	0x1C, 0x01, 0x0E, 0x0F, 0x39, 0x0C, 0x0D, 0x1A, 0x1B, 0x2B, 0x2B, 0x27, 0x28,
	0x29, 0x33, 0x34, 0x35, 0x3A,                                                   /* caps */
	0x3B, 0x3C, 0x3D, 0x3E, 0x3F, 0x40, 0x41, 0x42, 0x43, 0x44, 0x57, 0x58,         /* F1-12 */
	E0 | 0x37, 0x46, 0, E0 | 0x52, E0 | 0x47, E0 | 0x49, E0 | 0x53, E0 | 0x4F,
	E0 | 0x51, E0 | 0x4D, E0 | 0x4B, E0 | 0x50, E0 | 0x48,                          /* arrows */
	0x45, E0 | 0x35, 0x37, 0x4A, 0x4E, E0 | 0x1C,                                   /* keypad */
	0x4F, 0x50, 0x51, 0x4B, 0x4C, 0x4D, 0x47, 0x48, 0x49, 0x52, 0x53, 0x56, E0 | 0x5D,
};
static const uint16_t hid_mod[8] = {
	0x1D, 0x2A, 0x38, E0 | 0x5B, E0 | 0x1D, 0x36, E0 | 0x38, E0 | 0x5C
};

static uint16_t usage_code(uint8_t u)
{
	if (u < 4 || u - 4u >= sizeof(hid_sc) / sizeof(hid_sc[0])) return 0;
	return hid_sc[u - 4];
}

static void key_change(struct input_dev *d, uint8_t usage, int down)
{
	uint16_t code = usage_code(usage);
	if (!code) return;
	input_usb_key(d, code, down, 0x70000u | usage);
	if (down) {
		int delay, period;
		input_dev_rep(d, &delay, &period);
		rep_at = kernel_ticks + (uint64_t)delay * TIMER_HZ / 1000;
		rep_dev = d;
		rep_code = code;
	} else if (rep_code == code) {
		rep_code = 0;
	}
}

static int in_report(const uint8_t *r, uint8_t u)
{
	for (int i = 2; i < 8; i++)
		if (r[i] == u) return 1;
	return 0;
}

void hid_kbd_report(struct input_dev *d, uint8_t prev[8], const uint8_t *r)
{
	if (r[2] == 1) return;                 /* too many keys held: nothing is known */
	for (int i = 0; i < 8; i++)            /* the modifiers: usages E0..E7 */
		if ((r[0] ^ prev[0]) & (1u << i))
			input_usb_key(d, hid_mod[i], (r[0] >> i) & 1, 0x700E0u + (uint32_t)i);
	for (int i = 2; i < 8; i++)
		if (prev[i] && !in_report(r, prev[i]))
			key_change(d, prev[i], 0);
	for (int i = 2; i < 8; i++)
		if (r[i] && !in_report(prev, r[i]))
			key_change(d, r[i], 1);
	for (int i = 0; i < 8; i++) prev[i] = r[i];
}

void hid_kbd_keys(struct input_dev *d, uint8_t held[32], const uint8_t now[32])
{
	uint8_t mods = held[0xE0 / 8] ^ now[0xE0 / 8];
	for (int i = 0; i < 8; i++)
		if (mods & (1u << i))
			input_usb_key(d, hid_mod[i], (now[0xE0 / 8] >> i) & 1, 0x700E0u + (uint32_t)i);
	for (int down = 0; down < 2; down++)       /* what was let go first */
		for (unsigned u = 4; u < 0xE0; u++)
			if ((held[u / 8] ^ now[u / 8]) & (1u << (u % 8)) && (now[u / 8] >> (u % 8) & 1) == down)
				key_change(d, (uint8_t)u, down);
	for (int i = 0; i < 32; i++) held[i] = now[i];
}

int hid_kbd_repeat_due(void)
{
	return rep_code && (int64_t)(kernel_ticks - rep_at) >= 0;
}

void hid_kbd_repeat_run(void)
{
	uint16_t c = rep_code;
	if (c && (int64_t)(kernel_ticks - rep_at) >= 0) {
		int delay, period;
		input_dev_rep(rep_dev, &delay, &period);
		rep_at = kernel_ticks + (uint64_t)(period > 0 ? period : 33) * TIMER_HZ / 1000;
		input_usb_key(rep_dev, c, 1, 0);   /* as Linux's autorepeat: the key alone, value 2 */
	}
}
