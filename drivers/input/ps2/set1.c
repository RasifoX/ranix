/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* PC keyboard bytes (scan code set 1, as a translating i8042 hands them
 * over) to keycodes, as Linux's atkbd. Pure, so tests/host_kbd_model.c feeds
 * it byte sequences on the host. */
#include "set1.h"

/* The index is the set 1 code, 0x80 more after an E0 (and for Pause, which
 * comes after E1 1D), the value the key's code. Read from a Linux 5.15 AT
 * keyboard with EVIOCGKEYCODE. 0: no key (atkbd warns, reports only the
 * scancode); 255: not a key (the shifts a keyboard fakes around the arrows). */
const uint8_t atkbd_keycode[256] = {
	  0,   1,   2,   3,   4,   5,   6,   7,   8,   9,  10,  11,  12,  13,  14,  15,
	 16,  17,  18,  19,  20,  21,  22,  23,  24,  25,  26,  27,  28,  29,  30,  31,
	 32,  33,  34,  35,  36,  37,  38,  39,  40,  41,  42,  43,  44,  45,  46,  47,
	 48,  49,  50,  51,  52,  53,  54,  55,  56,  57,  58,  59,  60,  61,  62,  63,
	 64,  65,  66,  67,  68,  69,  70,  71,  72,  73,  74,  75,  76,  77,  78,  79,
	 80,  81,  82,  83,  99,   0,  86,  87,  88, 117,   0,   0,  95, 183, 184, 185,
	  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0, 193,   0,
	 93,   0,   0,  89,   0,   0,  85,  91,  90,  92,   0,  94,   0, 124, 121,   0,
	  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
	165,   0,   0,   0,   0,   0,   0,   0,   0, 163,   0,   0,  96,  97,   0,   0,
	113, 140, 164,   0, 166,   0,   0,   0,   0,   0, 255,   0,   0,   0, 114,   0,
	115,   0, 172,   0,   0,  98, 255,  99, 100,   0,   0,   0,   0,   0,   0,   0,
	  0,   0,   0,   0,   0, 119, 119, 102, 103, 104,   0, 105, 112, 106, 118, 107,
	108, 109, 110, 111,   0,   0,   0,   0,   0,   0,   0, 125, 126, 127, 116, 142,
	  0,   0,   0, 143,   0, 217, 156, 173, 128, 159, 158, 157, 155, 226,   0, 112,
	  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
};

int set1_decode(struct set1_dec *d, uint8_t b, uint16_t *code, int *down)
{
	if (b == 0xE0) { d->e0 = 1; return 0; }
	if (b == 0xE1) { d->e1 = 2; return 0; }
	unsigned idx = b & 0x7F;
	if (d->e1) {                     /* Pause: E1 1D 45, the 45 counts */
		if (--d->e1) return 0;
		idx |= 0x80;
	} else if (d->e0) {
		idx |= 0x80;
	}
	d->e0 = 0;
	uint8_t k = atkbd_keycode[idx];
	if (!k || k == 255) return 0;
	*code = k;
	*down = !(b & 0x80);
	return 1;
}
