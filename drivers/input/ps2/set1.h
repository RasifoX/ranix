/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef DRIVERS_INPUT_PS2_SET1_H
#define DRIVERS_INPUT_PS2_SET1_H

#ifdef HOST_TEST
#include <stdint.h>
#else
#include <uapi/types.h>
#endif

extern const uint8_t atkbd_keycode[256];   /* set 1 byte (0x80 more after E0) to keycode */

struct set1_dec { uint8_t e0, e1; };       /* the prefixes seen so far */

/* One byte; 1 with *code and *down when it ends a key, 0 for a prefix or a
 * byte that is no key */
int set1_decode(struct set1_dec *d, uint8_t b, uint16_t *code, int *down);

#endif
